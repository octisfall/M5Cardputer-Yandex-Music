"""Build Arduino's TLS client with an invalid socket after cleanup."""

from pathlib import Path

Import("env")


def patch_tls_client(build_env, node):
    source = Path(node.srcnode().get_abspath())
    original = source.read_text()
    reset = "    memset(ssl_client, 0, sizeof(sslclient_context));\n"
    restore_timeout = "    ssl_client->handshake_timeout = handshake_timeout;"
    cleanup = reset + "    \n" + restore_timeout
    if original.count(cleanup) != 1:
        raise RuntimeError("Review the WiFiClientSecure socket cleanup for this Arduino SDK")
    patched = original.replace(cleanup, reset + "    ssl_client->socket = -1;\n\n" + restore_timeout)
    target = Path(build_env.subst("$BUILD_DIR")) / "patched" / source.name
    target.parent.mkdir(parents=True, exist_ok=True)
    if not target.exists() or target.read_text() != patched:
        target.write_text(patched)
    return build_env.File(str(target))


env.AddBuildMiddleware(patch_tls_client, "*/WiFiClientSecure/src/ssl_client.cpp")
