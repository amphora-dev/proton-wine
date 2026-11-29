/*
 * Shared Android gamepad protocol between wineandroid.drv (host) and winebus.sys
 *
 * Copyright 2026 Amphora Contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef __WINE_ANDROID_GAMEPAD_H
#define __WINE_ANDROID_GAMEPAD_H

#include <stdint.h>

/* Matches IOCTL_GAMEPAD_CONNECT in dlls/wineandroid.drv/device.c */
#define ANDROID_GAMEPAD_IOCTL_CODE   14

#define ANDROID_GAMEPAD_SHM_MAGIC    0x41475031u /* "AGP1" */
#define ANDROID_GAMEPAD_SHM_VERSION  1u
#define ANDROID_GAMEPAD_SHM_SIZE     4096u
#define ANDROID_GAMEPAD_MAX_DEVICES  16u
#define ANDROID_GAMEPAD_NAME_MAX     128u

/* Button bitmask (matches winebus hid_device_add_gamepad / XInput layout) */
#define ANDROID_GP_BTN_A             (1u << 0)
#define ANDROID_GP_BTN_B             (1u << 1)
#define ANDROID_GP_BTN_X             (1u << 2)
#define ANDROID_GP_BTN_Y             (1u << 3)
#define ANDROID_GP_BTN_LB            (1u << 4)
#define ANDROID_GP_BTN_RB            (1u << 5)
#define ANDROID_GP_BTN_BACK          (1u << 6)
#define ANDROID_GP_BTN_START         (1u << 7)
#define ANDROID_GP_BTN_L3            (1u << 8)
#define ANDROID_GP_BTN_R3            (1u << 9)
#define ANDROID_GP_BTN_DPAD_UP       (1u << 10)
#define ANDROID_GP_BTN_DPAD_RIGHT    (1u << 11)
#define ANDROID_GP_BTN_DPAD_DOWN     (1u << 12)
#define ANDROID_GP_BTN_DPAD_LEFT     (1u << 13)
#define ANDROID_GP_BTN_GUIDE         (1u << 16)

/* Device capability flags */
#define ANDROID_GP_FLAG_RUMBLE       (1u << 0)
#define ANDROID_GP_FLAG_VIRTUAL      (1u << 1)

/* Bus types matching dlls/winebus.sys/unixlib.h enum bus_type */
#define ANDROID_GP_BUS_UNKNOWN       0u
#define ANDROID_GP_BUS_USB           1u
#define ANDROID_GP_BUS_BLUETOOTH     2u

struct android_gamepad_state
{
    uint32_t buttons;   /* ANDROID_GP_BTN_* */
    int16_t  lx;        /* -32768..32767 (left = -, right = +) */
    int16_t  ly;        /* -32768..32767 (XInput: down = -, up = +) */
    int16_t  rx;        /* -32768..32767 (left = -, right = +) */
    int16_t  ry;        /* -32768..32767 (XInput: down = -, up = +) */
    int16_t  lt;        /* 0..32767 */
    int16_t  rt;        /* 0..32767 */
    int8_t   hat_x;     /* -1 left, 0 center, +1 right */
    int8_t   hat_y;     /* -1 up,   0 center, +1 down  */
    uint16_t reserved;
};

struct android_gamepad_shm
{
    uint32_t magic;
    uint32_t version;
    uint32_t seq;       /* single-writer seqlock: odd while updating, even when stable */
    uint32_t pad0;
    struct android_gamepad_state state;
    uint32_t pad[8];
};

enum android_gamepad_msg_type
{
    ANDROID_GP_MSG_ADD    = 1, /* host -> winebus, carries 2 SCM_RIGHTS fds: [memfd, eventfd] */
    ANDROID_GP_MSG_REMOVE = 2, /* host -> winebus */
    ANDROID_GP_MSG_RUMBLE = 3, /* winebus -> host (non-blocking, may be coalesced/dropped) */
};

struct android_gamepad_msg
{
    uint32_t type;
    uint32_t id;
    union
    {
        struct
        {
            uint16_t vid;
            uint16_t pid;
            uint16_t version;
            uint16_t bus_type;
            uint32_t flags;
            char     name[ANDROID_GAMEPAD_NAME_MAX];
        } add;
        struct
        {
            uint16_t low_freq;
            uint16_t high_freq;
            uint32_t duration_ms;
        } rumble;
    } u;
};

#endif /* __WINE_ANDROID_GAMEPAD_H */
