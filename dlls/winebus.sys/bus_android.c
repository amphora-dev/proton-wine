/*
 * Plug and Play support for Android gamepads via wineandroid.drv host socket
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#ifdef __ANDROID__
# include <sys/eventfd.h>
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winnls.h"
#include "winternl.h"
#include "ddk/wdm.h"
#include "ddk/hidtypes.h"
#include "ddk/hidsdi.h"
#include "hidusage.h"

#include "wine/android_gamepad.h"
#include "wine/debug.h"
#include "wine/hid.h"
#include "wine/unixlib.h"

#include "unix_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(hid);

#ifdef __ANDROID__

#define ANDROID_IPC_DEFAULT_NAME "\0\\Device\\WineAndroid"

struct android_gamepad_device
{
    struct unix_device unix_device;
    uint32_t id;
    int memfd;
    int eventfd;
    const struct android_gamepad_shm *shm;
    BOOL started;
    BOOL initial_sent;
    BOOL removed;
    BOOL has_rumble;
    struct android_gamepad_state last_state;
};

static pthread_mutex_t android_cs = PTHREAD_MUTEX_INITIALIZER;
static struct list event_queue = LIST_INIT(event_queue);
static struct list device_list = LIST_INIT(device_list);
static int ctrl_fd = -1;
static int wake_fd = -1;
static BOOL stop_requested;

static inline struct android_gamepad_device *impl_from_unix_device(struct unix_device *iface)
{
    return CONTAINING_RECORD(iface, struct android_gamepad_device, unix_device);
}

static void wake_poll_loop_locked(void)
{
    uint64_t one = 1;
    ssize_t ret;

    if (wake_fd >= 0)
    {
        ret = write(wake_fd, &one, sizeof(one));
        (void)ret;
    }
}

static struct android_gamepad_device *find_device_by_id_locked(uint32_t id)
{
    struct android_gamepad_device *impl;

    LIST_FOR_EACH_ENTRY(impl, &device_list, struct android_gamepad_device, unix_device.entry)
        if (!impl->removed && impl->id == id) return impl;
    return NULL;
}

static BOOL read_shm_snapshot(const struct android_gamepad_shm *shm, struct android_gamepad_state *out)
{
    unsigned int tries;

    for (tries = 0; tries < 64; tries++)
    {
        uint32_t s1 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        *out = shm->state;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&shm->seq, __ATOMIC_RELAXED) == s1) return TRUE;
    }
    return FALSE;
}

static void apply_state_to_report(struct android_gamepad_device *impl, const struct android_gamepad_state *st)
{
    struct unix_device *iface = &impl->unix_device;
    struct hid_device_state *state = &iface->hid_device_state;
    LONG hat_x = st->hat_x;
    LONG hat_y = st->hat_y;
    uint32_t buttons = st->buttons;
    unsigned int i;

    if (!hat_x)
    {
        if (buttons & ANDROID_GP_BTN_DPAD_LEFT) hat_x = -1;
        else if (buttons & ANDROID_GP_BTN_DPAD_RIGHT) hat_x = 1;
    }
    if (!hat_y)
    {
        if (buttons & ANDROID_GP_BTN_DPAD_UP) hat_y = -1;
        else if (buttons & ANDROID_GP_BTN_DPAD_DOWN) hat_y = 1;
    }

    if (hat_y < 0) buttons |= ANDROID_GP_BTN_DPAD_UP;
    else if (hat_y > 0) buttons |= ANDROID_GP_BTN_DPAD_DOWN;
    if (hat_x < 0) buttons |= ANDROID_GP_BTN_DPAD_LEFT;
    else if (hat_x > 0) buttons |= ANDROID_GP_BTN_DPAD_RIGHT;

    hid_device_set_abs_axis(iface, 0, st->lx);
    hid_device_set_abs_axis(iface, 1, st->ly);
    hid_device_set_abs_axis(iface, 2, st->rx);
    hid_device_set_abs_axis(iface, 3, st->ry);
    hid_device_set_abs_axis(iface, 4, st->lt);
    hid_device_set_abs_axis(iface, 5, st->rt);

    hid_device_set_hatswitch_x(iface, 0, hat_x);
    hid_device_set_hatswitch_y(iface, 0, hat_y);

    for (i = 0; i <= 13; i++)
        hid_device_set_button(iface, i, (buttons & (1u << i)) != 0);
    hid_device_set_button(iface, 16, (buttons & ANDROID_GP_BTN_GUIDE) != 0);

    impl->last_state = *st;
    impl->initial_sent = TRUE;
    bus_event_queue_input_report(&event_queue, iface, state->report_buf, state->report_len);
}

static void send_rumble_nonblocking(uint32_t id, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms)
{
    struct android_gamepad_msg msg;
    int fd;

    memset(&msg, 0, sizeof(msg));
    msg.type = ANDROID_GP_MSG_RUMBLE;
    msg.id = id;
    msg.u.rumble.low_freq = low_freq;
    msg.u.rumble.high_freq = high_freq;
    msg.u.rumble.duration_ms = duration_ms;

    pthread_mutex_lock(&android_cs);
    fd = ctrl_fd;
    if (fd >= 0)
    {
        ssize_t ret = send(fd, &msg, sizeof(msg), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (ret < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            WARN("rumble send failed for id %u: %s\n", id, strerror(errno));
    }
    pthread_mutex_unlock(&android_cs);
}

static void android_device_destroy(struct unix_device *iface)
{
    struct android_gamepad_device *impl = impl_from_unix_device(iface);
    int memfd, eventfd;

    pthread_mutex_lock(&android_cs);
    memfd = impl->memfd;
    eventfd = impl->eventfd;
    impl->memfd = -1;
    impl->eventfd = -1;
    pthread_mutex_unlock(&android_cs);

    if (impl->shm && impl->shm != MAP_FAILED)
        munmap((void *)impl->shm, ANDROID_GAMEPAD_SHM_SIZE);
    if (memfd >= 0) close(memfd);
    if (eventfd >= 0) close(eventfd);
}

static NTSTATUS android_device_start(struct unix_device *iface)
{
    struct android_gamepad_device *impl = impl_from_unix_device(iface);

    pthread_mutex_lock(&android_cs);
    impl->started = TRUE;
    wake_poll_loop_locked();
    pthread_mutex_unlock(&android_cs);
    return STATUS_SUCCESS;
}

static void android_device_stop(struct unix_device *iface)
{
    struct android_gamepad_device *impl = impl_from_unix_device(iface);

    pthread_mutex_lock(&android_cs);
    impl->started = FALSE;
    impl->removed = TRUE;
    if (impl->unix_device.entry.next)
    {
        list_remove(&impl->unix_device.entry);
        impl->unix_device.entry.next = NULL;
        impl->unix_device.entry.prev = NULL;
    }
    wake_poll_loop_locked();
    pthread_mutex_unlock(&android_cs);
}

static NTSTATUS android_haptics_start(struct unix_device *iface, UINT duration_ms,
                                      USHORT rumble_intensity, USHORT buzz_intensity,
                                      USHORT left_intensity, USHORT right_intensity)
{
    struct android_gamepad_device *impl = impl_from_unix_device(iface);
    uint16_t low = rumble_intensity ? rumble_intensity : left_intensity;
    uint16_t high = buzz_intensity ? buzz_intensity : right_intensity;

    if (!impl->has_rumble) return STATUS_NOT_SUPPORTED;
    send_rumble_nonblocking(impl->id, low, high, duration_ms);
    return STATUS_SUCCESS;
}

static NTSTATUS android_haptics_stop(struct unix_device *iface)
{
    struct android_gamepad_device *impl = impl_from_unix_device(iface);

    if (!impl->has_rumble) return STATUS_NOT_SUPPORTED;
    send_rumble_nonblocking(impl->id, 0, 0, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS android_physical_device_control(struct unix_device *iface, USAGE control)
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS android_physical_device_set_gain(struct unix_device *iface, BYTE percent)
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS android_physical_effect_control(struct unix_device *iface, BYTE index,
                                                USAGE control, BYTE iterations)
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS android_physical_effect_update(struct unix_device *iface, BYTE index,
                                               struct effect_params *params)
{
    return STATUS_NOT_SUPPORTED;
}

static const struct hid_device_vtbl android_device_vtbl =
{
    android_device_destroy,
    android_device_start,
    android_device_stop,
    android_haptics_start,
    android_haptics_stop,
    android_physical_device_control,
    android_physical_device_set_gain,
    android_physical_effect_control,
    android_physical_effect_update,
};

static NTSTATUS build_android_report_descriptor(struct unix_device *iface, BOOL has_rumble)
{
    static const USAGE_AND_PAGE device_usage =
    {
        .UsagePage = HID_USAGE_PAGE_GENERIC,
        .Usage = HID_USAGE_GENERIC_GAMEPAD,
    };

    if (!hid_device_begin_report_descriptor(iface, &device_usage)) return STATUS_NO_MEMORY;
    if (!hid_device_add_gamepad(iface)) return STATUS_NO_MEMORY;
    if (has_rumble && !hid_device_add_haptics(iface)) return STATUS_NO_MEMORY;
    if (!hid_device_end_report_descriptor(iface)) return STATUS_NO_MEMORY;
    return STATUS_SUCCESS;
}

static void handle_add_device_locked(const struct android_gamepad_msg *msg, int memfd, int evfd)
{
    struct device_desc desc;
    struct android_gamepad_device *impl, *existing;
    void *mapped;
    const struct android_gamepad_shm *shm;
    char serial[32];
    char name[ANDROID_GAMEPAD_NAME_MAX];
    BOOL has_rumble = (msg->u.add.flags & ANDROID_GP_FLAG_RUMBLE) != 0;

    if ((existing = find_device_by_id_locked(msg->id)))
    {
        existing->removed = TRUE;
        bus_event_queue_device_removed(&event_queue, &existing->unix_device);
    }

    mapped = mmap(NULL, ANDROID_GAMEPAD_SHM_SIZE, PROT_READ, MAP_SHARED, memfd, 0);
    if (mapped == MAP_FAILED)
    {
        ERR("mmap failed for gamepad %u: %s\n", msg->id, strerror(errno));
        close(memfd);
        close(evfd);
        return;
    }

    shm = (const struct android_gamepad_shm *)mapped;
    if (shm->magic != ANDROID_GAMEPAD_SHM_MAGIC || shm->version != ANDROID_GAMEPAD_SHM_VERSION)
    {
        ERR("invalid gamepad shm header magic=%#x ver=%u\n", shm->magic, shm->version);
        munmap(mapped, ANDROID_GAMEPAD_SHM_SIZE);
        close(memfd);
        close(evfd);
        return;
    }

    memset(&desc, 0, sizeof(desc));
    desc.vid = msg->u.add.vid ? msg->u.add.vid : 0x045e;
    desc.pid = msg->u.add.pid ? msg->u.add.pid : 0x028e;
    desc.version = msg->u.add.version ? msg->u.add.version : 0x0114;
    desc.input = -1;
    desc.uid = msg->id;
    desc.bus_type = msg->u.add.bus_type < BUS_TYPE_COUNT ? msg->u.add.bus_type : BUS_TYPE_UNKNOWN;
    desc.is_gamepad = TRUE;
    ntdll_umbstowcs("Android", 8, desc.manufacturer, ARRAY_SIZE(desc.manufacturer));

    memcpy(name, msg->u.add.name, sizeof(name));
    name[sizeof(name) - 1] = '\0';
    if (!name[0]) strcpy(name, "Android Gamepad");
    ntdll_umbstowcs(name, strlen(name) + 1, desc.product, ARRAY_SIZE(desc.product));

    snprintf(serial, sizeof(serial), "%08x", msg->id);
    ntdll_umbstowcs(serial, strlen(serial) + 1, desc.serialnumber, ARRAY_SIZE(desc.serialnumber));

    if (!(impl = hid_device_create(&android_device_vtbl, sizeof(struct android_gamepad_device))))
    {
        munmap(mapped, ANDROID_GAMEPAD_SHM_SIZE);
        close(memfd);
        close(evfd);
        return;
    }

    impl->id = msg->id;
    impl->memfd = memfd;
    impl->eventfd = evfd;
    impl->shm = shm;
    impl->has_rumble = has_rumble;

    if (build_android_report_descriptor(&impl->unix_device, has_rumble))
    {
        impl->unix_device.vtbl->destroy(&impl->unix_device);
        free(impl);
        return;
    }

    list_add_tail(&device_list, &impl->unix_device.entry);
    TRACE("added Android gamepad id=%u %s\n", impl->id, debugstr_device_desc(&desc));
    bus_event_queue_device_created(&event_queue, &impl->unix_device, &desc);
}

static void handle_remove_device_locked(uint32_t id)
{
    struct android_gamepad_device *impl = find_device_by_id_locked(id);

    if (!impl) return;
    TRACE("removed Android gamepad id=%u\n", id);
    impl->removed = TRUE;
    bus_event_queue_device_removed(&event_queue, &impl->unix_device);
}

static void drain_ctrl_socket_locked(void)
{
    for (;;)
    {
        struct android_gamepad_msg body;
        struct iovec iov;
        struct msghdr msg;
        char control[CMSG_SPACE(sizeof(int) * 2)];
        int fds[2] = { -1, -1 };
        int fd_count = 0;
        ssize_t ret;
        struct cmsghdr *cmsg;

        if (ctrl_fd < 0) return;

        memset(&msg, 0, sizeof(msg));
        iov.iov_base = &body;
        iov.iov_len = sizeof(body);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);

        ret = recvmsg(ctrl_fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (ret < 0)
        {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            WARN("ctrl socket recvmsg failed: %s\n", strerror(errno));
            close(ctrl_fd);
            ctrl_fd = -1;
            return;
        }
        if (ret == 0)
        {
            TRACE("ctrl socket closed by host\n");
            close(ctrl_fd);
            ctrl_fd = -1;
            return;
        }

        for (cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg))
        {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS)
            {
                int n = (int)((cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                int *arr = (int *)CMSG_DATA(cmsg);
                int i;
                for (i = 0; i < n; i++)
                {
                    if (fd_count < 2) fds[fd_count++] = arr[i];
                    else close(arr[i]);
                }
            }
        }

        if ((size_t)ret < sizeof(body))
        {
            if (fds[0] >= 0) close(fds[0]);
            if (fds[1] >= 0) close(fds[1]);
            continue;
        }

        if (body.type == ANDROID_GP_MSG_ADD)
        {
            if (fd_count == 2) handle_add_device_locked(&body, fds[0], fds[1]);
            else
            {
                WARN("ANDROID_GP_MSG_ADD missing fds (%d)\n", fd_count);
                if (fds[0] >= 0) close(fds[0]);
                if (fds[1] >= 0) close(fds[1]);
            }
        }
        else if (body.type == ANDROID_GP_MSG_REMOVE)
        {
            if (fds[0] >= 0) close(fds[0]);
            if (fds[1] >= 0) close(fds[1]);
            handle_remove_device_locked(body.id);
        }
        else
        {
            if (fds[0] >= 0) close(fds[0]);
            if (fds[1] >= 0) close(fds[1]);
        }
    }
}

static socklen_t get_android_ipc_addr(struct sockaddr_un *addr)
{
    const char *env = getenv("WINE_ANDROID_SOCKET");
    size_t len;

    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (env && env[0] && (len = strlen(env)) < sizeof(addr->sun_path) - 1)
    {
        addr->sun_path[0] = '\0';
        memcpy(addr->sun_path + 1, env, len);
        return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + len);
    }
    memcpy(addr->sun_path, ANDROID_IPC_DEFAULT_NAME, sizeof(ANDROID_IPC_DEFAULT_NAME) - 1);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + sizeof(ANDROID_IPC_DEFAULT_NAME) - 1);
}

static int connect_host_gamepad_hub(void)
{
    struct sockaddr_un addr;
    socklen_t addr_len;
    int sock, code, status = -1, fd = -1;
    struct { int hwnd; BOOL opengl; } hdr = { 0, FALSE };
    struct iovec req_iov[2];
    struct msghdr req_msg;
    struct iovec rep_iov[1];
    struct msghdr rep_msg;
    char control[CMSG_SPACE(sizeof(int))];
    struct cmsghdr *cmsg;
    ssize_t ret;

    if (!getenv("WINE_ANDROID_SOCKET")) return -1;

    sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (sock < 0) return -1;

    addr_len = get_android_ipc_addr(&addr);
    if (connect(sock, (const struct sockaddr *)&addr, addr_len) < 0)
    {
        TRACE("cannot connect to Android host socket: %s\n", strerror(errno));
        close(sock);
        return -1;
    }

    code = ANDROID_GAMEPAD_IOCTL_CODE;
    req_iov[0].iov_base = &code;
    req_iov[0].iov_len = sizeof(code);
    req_iov[1].iov_base = &hdr;
    req_iov[1].iov_len = sizeof(hdr);
    memset(&req_msg, 0, sizeof(req_msg));
    req_msg.msg_iov = req_iov;
    req_msg.msg_iovlen = 2;

    do
    {
        ret = sendmsg(sock, &req_msg, MSG_NOSIGNAL);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0)
    {
        close(sock);
        return -1;
    }

    rep_iov[0].iov_base = &status;
    rep_iov[0].iov_len = sizeof(status);
    memset(&rep_msg, 0, sizeof(rep_msg));
    rep_msg.msg_iov = rep_iov;
    rep_msg.msg_iovlen = 1;
    rep_msg.msg_control = control;
    rep_msg.msg_controllen = sizeof(control);

    do
    {
        ret = recvmsg(sock, &rep_msg, MSG_CMSG_CLOEXEC);
    } while (ret < 0 && errno == EINTR);
    close(sock);

    if (ret < (ssize_t)sizeof(status) || status != 0)
    {
        WARN("IOCTL_GAMEPAD_CONNECT failed (ret=%zd status=%d)\n", ret, status);
        return -1;
    }

    for (cmsg = CMSG_FIRSTHDR(&rep_msg); cmsg; cmsg = CMSG_NXTHDR(&rep_msg, cmsg))
    {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
            cmsg->cmsg_len >= CMSG_LEN(sizeof(int)))
        {
            memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
            break;
        }
    }

    if (fd >= 0)
    {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    return fd;
}

NTSTATUS android_bus_init(void *args)
{
    int fd, wfd;

    TRACE("args %p\n", args);

    if ((fd = connect_host_gamepad_hub()) < 0)
        return STATUS_NOT_SUPPORTED;

    if ((wfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) < 0)
    {
        close(fd);
        return STATUS_UNSUCCESSFUL;
    }

    pthread_mutex_lock(&android_cs);
    ctrl_fd = fd;
    wake_fd = wfd;
    stop_requested = FALSE;
    drain_ctrl_socket_locked();
    pthread_mutex_unlock(&android_cs);

    return STATUS_SUCCESS;
}

NTSTATUS android_bus_wait(void *args)
{
    struct bus_event *result = args;
    struct pollfd pfds[2 + ANDROID_GAMEPAD_MAX_DEVICES];
    uint32_t dev_ids[ANDROID_GAMEPAD_MAX_DEVICES];
    nfds_t nfds;
    unsigned int i, dev_count;
    int ret;

    /* cleanup previously returned event */
    bus_event_cleanup(result);

    for (;;)
    {
        struct android_gamepad_device *impl;

        pthread_mutex_lock(&android_cs);
        if (bus_event_queue_pop(&event_queue, result))
        {
            pthread_mutex_unlock(&android_cs);
            return STATUS_PENDING;
        }
        if (stop_requested)
        {
            bus_event_queue_destroy(&event_queue);
            if (ctrl_fd >= 0) { close(ctrl_fd); ctrl_fd = -1; }
            if (wake_fd >= 0) { close(wake_fd); wake_fd = -1; }
            pthread_mutex_unlock(&android_cs);
            return STATUS_SUCCESS;
        }

        /* Emit an initial report for newly started devices so pre-held inputs are visible. */
        LIST_FOR_EACH_ENTRY(impl, &device_list, struct android_gamepad_device, unix_device.entry)
        {
            if (impl->started && !impl->removed && !impl->initial_sent)
            {
                struct android_gamepad_state st;
                if (read_shm_snapshot(impl->shm, &st))
                    apply_state_to_report(impl, &st);
            }
        }
        if (bus_event_queue_pop(&event_queue, result))
        {
            pthread_mutex_unlock(&android_cs);
            return STATUS_PENDING;
        }

        nfds = 0;
        pfds[nfds].fd = wake_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        if (ctrl_fd >= 0)
        {
            pfds[nfds].fd = ctrl_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        dev_count = 0;
        LIST_FOR_EACH_ENTRY(impl, &device_list, struct android_gamepad_device, unix_device.entry)
        {
            if (impl->started && !impl->removed && dev_count < ANDROID_GAMEPAD_MAX_DEVICES)
            {
                pfds[nfds].fd = impl->eventfd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                dev_ids[dev_count] = impl->id;
                nfds++;
                dev_count++;
            }
        }
        pthread_mutex_unlock(&android_cs);

        ret = poll(pfds, nfds, -1);
        if (ret < 0)
        {
            if (errno == EINTR) continue;
            WARN("poll failed: %s\n", strerror(errno));
            continue;
        }

        pthread_mutex_lock(&android_cs);
        if (pfds[0].revents & POLLIN)
        {
            uint64_t val;
            ssize_t r = read(wake_fd, &val, sizeof(val));
            (void)r;
        }

        i = 1;
        if (ctrl_fd >= 0 && i < nfds && pfds[i].fd == ctrl_fd)
        {
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))
                drain_ctrl_socket_locked();
            i++;
        }

        for (; i < nfds; i++)
        {
            unsigned int slot_idx = i - (nfds - dev_count);
            if (pfds[i].revents & POLLIN)
            {
                if ((impl = find_device_by_id_locked(dev_ids[slot_idx])) &&
                    impl->started && impl->eventfd == pfds[i].fd)
                {
                    uint64_t val;
                    ssize_t r = read(impl->eventfd, &val, sizeof(val));
                    struct android_gamepad_state st;
                    (void)r;
                    if (read_shm_snapshot(impl->shm, &st))
                        apply_state_to_report(impl, &st);
                }
            }
        }
        pthread_mutex_unlock(&android_cs);
    }
}

NTSTATUS android_bus_stop(void *args)
{
    pthread_mutex_lock(&android_cs);
    stop_requested = TRUE;
    wake_poll_loop_locked();
    pthread_mutex_unlock(&android_cs);
    return STATUS_SUCCESS;
}

#else

NTSTATUS android_bus_init(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS android_bus_wait(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS android_bus_stop(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* __ANDROID__ */
