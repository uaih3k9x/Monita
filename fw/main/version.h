// 固件版本号——每次发版 FW_VERSION +1（OTA 比对 monita.ver 用整数，界面展示为 v1.xx）
#pragma once
#define FW_MAJOR    1
#define FW_VERSION  67
#define FW_VER_FMT  "v%d.%02d"
#define FW_VER_ARGS FW_MAJOR, FW_VERSION
