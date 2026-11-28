from contextlib import contextmanager
import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import time
from urllib.parse import urlsplit

MUSIC_QUALITIES = {"low": (96, 16000), "normal": (128, 24000), "high": (192, 32000)}
LIBRARY_PAGE = 12
SEARCH_LIMIT = 24


class MusicError(Exception):
    def __init__(self, status, message):
        self.status = status
        self.message = message


class Music:
    def __init__(self, token_file):
        self.token_file = token_file
        self.lock = threading.Lock()
        self.token = None
        self.client = None
        self.likes = []
        self.refresh_at = 0
        self.pair_lock = threading.Lock()
        self.pair_ready = threading.Event()
        self.pair_thread = None
        self.pair_code = None

    def pairing(self):
        with self.pair_lock:
            if self.pair_thread is None or not self.pair_thread.is_alive():
                self.pair_code = None
                self.pair_ready.clear()
                self.pair_thread = threading.Thread(target=self._pair, daemon=True)
                self.pair_thread.start()
        if not self.pair_ready.wait(8) or self.pair_code is None:
            raise MusicError(503, "music_login_unavailable")
        return self.pair_code

    def _pair(self):
        def show_code(code):
            self.pair_code = {"url": code.verification_url, "code": code.user_code}
            self.pair_ready.set()

        try:
            link_account(self.token_file, show_code)
        except Exception:
            self.pair_code = None
        finally:
            self.pair_ready.set()

    @contextmanager
    def session(self):
        try:
            token = self.token_file.read_text().strip()
        except OSError:
            token = ""
        if not token:
            raise MusicError(503, "music_not_linked")
        try:
            from yandex_music import Client
            from yandex_music.exceptions import UnauthorizedError
        except ImportError:
            raise MusicError(503, "music_library_unavailable") from None

        try:
            with self.lock:
                if self.token != token:
                    self.client = Client(token).init(timeout=8)
                    self.token = token
                    self.refresh_at = 0
                yield self.client
        except MusicError:
            raise
        except UnauthorizedError:
            raise MusicError(503, "music_not_linked") from None
        except Exception:
            raise MusicError(502, "yandex_music_unavailable") from None

    def liked_ids(self, client):
        if time.monotonic() >= self.refresh_at:
            library = client.users_likes_tracks(timeout=8)
            self.likes = [item.track_id for item in library.tracks] if library else []
            self.refresh_at = time.monotonic() + 300
        return self.likes

    @staticmethod
    def describe(track):
        return {
            "id": str(track.id),
            "title": (track.title or "Unknown track")[:100],
            "artist": ", ".join(artist.name for artist in track.artists if artist.name)[:100],
        }

    def browse(self, query=None, offset=0):
        with self.session() as client:
            if query is not None:
                result = client.search(query, type_="track", timeout=8)
                found = result.tracks.results if result and result.tracks else []
                items = [self.describe(track) for track in found[:SEARCH_LIMIT] if track.available]
                return {"items": items, "offset": 0, "total": len(items), "page_size": SEARCH_LIMIT}
            ids = self.liked_ids(client)
            offset = min(offset, (max(0, len(ids) - 1) // LIBRARY_PAGE) * LIBRARY_PAGE)
            page = ids[offset:offset + LIBRARY_PAGE]
            tracks = client.tracks(page, timeout=8) if page else []
            by_id = {str(track.id): track for track in tracks if track.available}
            items = []
            for index, item in enumerate(page, start=offset):
                track = by_id.get(str(item).split(":", 1)[0])
                if track is not None:
                    items.append(dict(self.describe(track), index=index))
            return {"items": items, "offset": offset, "total": len(ids), "page_size": LIBRARY_PAGE}

    def track(self, index, track_id, bitrate):
        with self.session() as client:
            count = 0
            if track_id is None:
                ids = self.liked_ids(client)
                count = len(ids)
                if not count:
                    raise MusicError(422, "no_liked_tracks")
                index %= count
                track_id = ids[index]
            tracks = client.tracks([track_id], timeout=8)
            if not tracks or not tracks[0].available:
                raise MusicError(409, "track_unavailable")
            track = tracks[0]
            options = [
                info for info in track.get_download_info(timeout=8)
                if info.codec == "mp3" and not info.preview
            ]
            if not options:
                raise MusicError(409, "track_unavailable")
            option = min(options, key=lambda info: (abs(info.bitrate_in_kbps - bitrate), info.bitrate_in_kbps))
            url = option.get_direct_link(timeout=8)
        if urlsplit(url).scheme != "https":
            raise MusicError(502, "music_url_unavailable")
        return url, dict(self.describe(track), index=index, count=count)

    @contextmanager
    def play(self, index=0, track_id=None, quality="low", start_ms=0):
        if quality not in MUSIC_QUALITIES:
            raise MusicError(400, "invalid_music_quality")
        bitrate, rate = MUSIC_QUALITIES[quality]
        url, metadata = self.track(index, track_id, bitrate)
        # A seekable output path lets FFmpeg write a PCM WAV header with the final size.
        with tempfile.TemporaryDirectory() as folder:
            output = Path(folder) / "track.wav"
            start = start_ms / 1000
            try:
                subprocess.run(
                    ["ffmpeg", "-nostdin", "-loglevel", "error", "-protocol_whitelist", "https,tls,tcp",
                     "-tls_verify", "1", "-rw_timeout", "8000000", "-f", "mp3", "-i", url,
                     "-ss", f"{start:.3f}", "-t", f"{1800 - start:.3f}",
                     "-ac", "1", "-ar", str(rate), "-c:a", "pcm_s16le", str(output)],
                    check=True, timeout=30, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                )
            except FileNotFoundError:
                raise MusicError(503, "music_decoder_unavailable") from None
            except (subprocess.SubprocessError, OSError):
                raise MusicError(502, "music_decode_failed") from None
            with output.open("rb") as source:
                yield source, output.stat().st_size, json.dumps(metadata, ensure_ascii=True, separators=(",", ":"))


def link_account(token_file, show_code):
    from yandex_music import Client

    token = Client().device_auth(on_code=show_code)
    token_file.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", dir=token_file.parent, delete=False) as file:
        stage = Path(file.name)
        try:
            file.write(token.access_token)
            file.close()
            stage.replace(token_file)
        finally:
            stage.unlink(missing_ok=True)


if __name__ == "__main__":
    import argparse

    os.umask(0o077)
    parser = argparse.ArgumentParser(description="Link Yandex Music for the Cardputer bridge.")
    parser.add_argument("token_file", type=Path)
    link_account(
        parser.parse_args().token_file,
        lambda code: print(f"Open {code.verification_url} and enter {code.user_code}", flush=True),
    )
    print("Yandex Music linked.")
