#pragma once

enum class DiskState { Closed, Starting, Ready, NoCard, Failed, Stopping };

constexpr char DiskHost[] = "192.168.4.1";
constexpr char DiskUrl[] = "http://192.168.4.1";

void openWirelessDisk();
void closeWirelessDisk();
DiskState wirelessDiskState();
const char* wirelessDiskName();
const char* wirelessDiskPassword();
