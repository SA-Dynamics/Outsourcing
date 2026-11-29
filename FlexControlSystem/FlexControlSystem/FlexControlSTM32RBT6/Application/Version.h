#ifndef VERSION_H
#define VERSION_H

/*
 * 固件版本号(全工程唯一来源)
 * ----------------------------------------------------------------------------
 * 通信协议第 10 节"获取固件版本": 上位机下发 0x19, 下位机回 0x1A + 3 字节
 * (major / minor / patch)。下面三个宏就是应答里那三个字节 ——
 * 改版本只改这里, 别在 FlexControl.c 里另写一份字面量。
 *
 * 上位机显示形式为 "major.minor.patch", 例如 0/1/0 显示成 "0.1.0"。
 * 三个值都必须 <= 255(协议里各占 1 字节)。
 */
#define FW_VERSION_MAJOR    0u
#define FW_VERSION_MINOR    1u
#define FW_VERSION_PATCH    0u

#endif /* VERSION_H */
