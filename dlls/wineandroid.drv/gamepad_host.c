/*
 * Android host-side gamepad hub (runs inside the JVM host process via wineandroid.so)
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

#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include "android.h"
#include "wine/android_gamepad.h"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001u
#endif

struct host_gamepad_slot
{
    BOOL active;
    uint32_t id;
    uint16_t vid;
    uint16_t pid;
    uint16_t version;
    uint16_t bus_type;
    uint32_t flags;
    char name[ANDROID_GAMEPAD_NAME_MAX];
    int memfd;
    int eventfd;
    struct android_gamepad_shm *shm;
};

static pthread_mutex_t gamepad_lock = PTHREAD_MUTEX_INITIALIZER;
static struct host_gamepad_slot slots[ANDROID_GAMEPAD_MAX_DEVICES];
static int bus_ctrl_fd = -1;
static ALooper *host_looper;
static JNIEnv *host_looper_env;

static int create_gamepad_memfd( const char *name )
{
    int fd = syscall( __NR_memfd_create, name, MFD_CLOEXEC );
    if (fd < 0) return -1;
    if (ftruncate( fd, ANDROID_GAMEPAD_SHM_SIZE ) < 0)
    {
        close( fd );
        return -1;
    }
    return fd;
}

static struct host_gamepad_slot *find_slot_locked( uint32_t id )
{
    unsigned int i;
    for (i = 0; i < ANDROID_GAMEPAD_MAX_DEVICES; i++)
        if (slots[i].active && slots[i].id == id) return &slots[i];
    return NULL;
}

static struct host_gamepad_slot *alloc_slot_locked( void )
{
    unsigned int i;
    for (i = 0; i < ANDROID_GAMEPAD_MAX_DEVICES; i++)
        if (!slots[i].active) return &slots[i];
    return NULL;
}

static void free_slot_locked( struct host_gamepad_slot *slot )
{
    if (slot->shm && slot->shm != MAP_FAILED)
        munmap( slot->shm, ANDROID_GAMEPAD_SHM_SIZE );
    if (slot->memfd >= 0) close( slot->memfd );
    if (slot->eventfd >= 0) close( slot->eventfd );
    memset( slot, 0, sizeof(*slot) );
    slot->memfd = -1;
    slot->eventfd = -1;
}

static int send_ctrl_msg_locked( const struct android_gamepad_msg *body, const int fds[2] )
{
    struct iovec iov;
    struct msghdr msg;
    char control[CMSG_SPACE( sizeof(int) * 2 )];
    ssize_t ret;

    if (bus_ctrl_fd < 0) return 0;

    memset( &msg, 0, sizeof(msg) );
    iov.iov_base = (void *)body;
    iov.iov_len = sizeof(*body);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    if (fds)
    {
        struct cmsghdr *cmsg;
        memset( control, 0, sizeof(control) );
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        cmsg = CMSG_FIRSTHDR( &msg );
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN( sizeof(int) * 2 );
        memcpy( CMSG_DATA( cmsg ), fds, sizeof(int) * 2 );
        msg.msg_controllen = cmsg->cmsg_len;
    }

    do
    {
        ret = sendmsg( bus_ctrl_fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT );
    } while (ret < 0 && errno == EINTR);

    if (ret < 0)
    {
        if (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN)
        {
            if (host_looper) pALooper_removeFd( host_looper, bus_ctrl_fd );
            close( bus_ctrl_fd );
            bus_ctrl_fd = -1;
        }
        return -errno;
    }
    return 0;
}

static void send_slot_add_locked( const struct host_gamepad_slot *slot )
{
    struct android_gamepad_msg msg;
    int fds[2];

    memset( &msg, 0, sizeof(msg) );
    msg.type = ANDROID_GP_MSG_ADD;
    msg.id = slot->id;
    msg.u.add.vid = slot->vid;
    msg.u.add.pid = slot->pid;
    msg.u.add.version = slot->version;
    msg.u.add.bus_type = slot->bus_type;
    msg.u.add.flags = slot->flags;
    memcpy( msg.u.add.name, slot->name, sizeof(msg.u.add.name) );
    fds[0] = slot->memfd;
    fds[1] = slot->eventfd;
    send_ctrl_msg_locked( &msg, fds );
}

static void send_slot_remove_locked( uint32_t id )
{
    struct android_gamepad_msg msg;

    memset( &msg, 0, sizeof(msg) );
    msg.type = ANDROID_GP_MSG_REMOVE;
    msg.id = id;
    send_ctrl_msg_locked( &msg, NULL );
}

static int looper_handle_gamepad_ctrl( int fd, int events, void *data )
{
    for (;;)
    {
        struct android_gamepad_msg msg;
        ssize_t ret;

        if (events & (ALOOPER_EVENT_HANGUP | ALOOPER_EVENT_ERROR))
        {
            pthread_mutex_lock( &gamepad_lock );
            if (bus_ctrl_fd == fd)
            {
                if (host_looper) pALooper_removeFd( host_looper, fd );
                close( fd );
                bus_ctrl_fd = -1;
            }
            pthread_mutex_unlock( &gamepad_lock );
            return 0;
        }

        ret = recv( fd, &msg, sizeof(msg), MSG_DONTWAIT );
        if (ret < 0)
        {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            pthread_mutex_lock( &gamepad_lock );
            if (bus_ctrl_fd == fd)
            {
                if (host_looper) pALooper_removeFd( host_looper, fd );
                close( fd );
                bus_ctrl_fd = -1;
            }
            pthread_mutex_unlock( &gamepad_lock );
            return 0;
        }
        if (ret == 0)
        {
            pthread_mutex_lock( &gamepad_lock );
            if (bus_ctrl_fd == fd)
            {
                if (host_looper) pALooper_removeFd( host_looper, fd );
                close( fd );
                bus_ctrl_fd = -1;
            }
            pthread_mutex_unlock( &gamepad_lock );
            return 0;
        }

        if ((size_t)ret >= sizeof(msg) && msg.type == ANDROID_GP_MSG_RUMBLE && host_looper_env)
        {
            device_call_gamepad_rumble( host_looper_env, (int)msg.id,
                                        (int)msg.u.rumble.low_freq,
                                        (int)msg.u.rumble.high_freq,
                                        (int)msg.u.rumble.duration_ms );
        }
    }
    return 1;
}

void gamepad_host_init( ALooper *looper, JNIEnv *env )
{
    unsigned int i;

    pthread_mutex_lock( &gamepad_lock );
    host_looper = looper;
    host_looper_env = env;
    for (i = 0; i < ANDROID_GAMEPAD_MAX_DEVICES; i++)
    {
        if (!slots[i].active)
        {
            slots[i].memfd = -1;
            slots[i].eventfd = -1;
        }
    }
    pthread_mutex_unlock( &gamepad_lock );
}

/* Called on the main looper thread from device.c IOCTL_GAMEPAD_CONNECT. */
int gamepad_host_connect( void )
{
    int pair[2];
    unsigned int i;

    if (socketpair( AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair ) < 0)
        return -errno;

    pthread_mutex_lock( &gamepad_lock );
    if (bus_ctrl_fd >= 0)
    {
        if (host_looper) pALooper_removeFd( host_looper, bus_ctrl_fd );
        close( bus_ctrl_fd );
        bus_ctrl_fd = -1;
    }

    if (host_looper &&
        pALooper_addFd( host_looper, pair[0], pair[0],
                        ALOOPER_EVENT_INPUT | ALOOPER_EVENT_HANGUP | ALOOPER_EVENT_ERROR,
                        looper_handle_gamepad_ctrl, NULL ) != 1)
    {
        pthread_mutex_unlock( &gamepad_lock );
        close( pair[0] );
        close( pair[1] );
        return -ENOMEM;
    }

    bus_ctrl_fd = pair[0];
    for (i = 0; i < ANDROID_GAMEPAD_MAX_DEVICES; i++)
    {
        if (slots[i].active) send_slot_add_locked( &slots[i] );
    }
    pthread_mutex_unlock( &gamepad_lock );
    return pair[1];
}

jboolean gamepad_connect_jni( JNIEnv *env, jobject obj, jint id, jint vid, jint pid,
                              jint version, jint bus_type, jint flags, jstring jname )
{
    struct host_gamepad_slot *slot;
    int memfd, evfd;
    void *mapped;
    const char *utf = NULL;
    struct android_gamepad_shm *shm;

    pthread_mutex_lock( &gamepad_lock );
    if ((slot = find_slot_locked( (uint32_t)id )))
    {
        pthread_mutex_unlock( &gamepad_lock );
        return JNI_TRUE;
    }
    if (!(slot = alloc_slot_locked()))
    {
        pthread_mutex_unlock( &gamepad_lock );
        return JNI_FALSE;
    }

    memfd = create_gamepad_memfd( "amphora-gamepad" );
    if (memfd < 0)
    {
        pthread_mutex_unlock( &gamepad_lock );
        return JNI_FALSE;
    }

    evfd = eventfd( 0, EFD_NONBLOCK | EFD_CLOEXEC );
    if (evfd < 0)
    {
        close( memfd );
        pthread_mutex_unlock( &gamepad_lock );
        return JNI_FALSE;
    }

    mapped = mmap( NULL, ANDROID_GAMEPAD_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0 );
    if (mapped == MAP_FAILED)
    {
        close( evfd );
        close( memfd );
        pthread_mutex_unlock( &gamepad_lock );
        return JNI_FALSE;
    }

    shm = (struct android_gamepad_shm *)mapped;
    memset( shm, 0, ANDROID_GAMEPAD_SHM_SIZE );
    shm->magic = ANDROID_GAMEPAD_SHM_MAGIC;
    shm->version = ANDROID_GAMEPAD_SHM_VERSION;
    shm->seq = 0;

    slot->active = TRUE;
    slot->id = (uint32_t)id;
    slot->vid = (uint16_t)vid;
    slot->pid = (uint16_t)pid;
    slot->version = (uint16_t)version;
    slot->bus_type = (uint16_t)bus_type;
    slot->flags = (uint32_t)flags;
    slot->memfd = memfd;
    slot->eventfd = evfd;
    slot->shm = shm;
    memset( slot->name, 0, sizeof(slot->name) );
    if (jname && (utf = (*env)->GetStringUTFChars( env, jname, NULL )))
    {
        size_t len = strlen( utf );
        if (len >= sizeof(slot->name)) len = sizeof(slot->name) - 1;
        memcpy( slot->name, utf, len );
        slot->name[len] = '\0';
        (*env)->ReleaseStringUTFChars( env, jname, utf );
    }
    else
    {
        strcpy( slot->name, "Android Gamepad" );
    }

    send_slot_add_locked( slot );
    pthread_mutex_unlock( &gamepad_lock );
    return JNI_TRUE;
}

void gamepad_disconnect_jni( JNIEnv *env, jobject obj, jint id )
{
    struct host_gamepad_slot *slot;

    pthread_mutex_lock( &gamepad_lock );
    if ((slot = find_slot_locked( (uint32_t)id )))
    {
        send_slot_remove_locked( slot->id );
        free_slot_locked( slot );
    }
    pthread_mutex_unlock( &gamepad_lock );
}

void gamepad_update_jni( JNIEnv *env, jobject obj, jint id, jint buttons,
                         jint lx, jint ly, jint rx, jint ry,
                         jint lt, jint rt, jint hat_x, jint hat_y )
{
    struct host_gamepad_slot *slot;
    struct android_gamepad_state st;
    uint64_t one = 1;
    uint32_t s;
    ssize_t ret;

    memset( &st, 0, sizeof(st) );
    st.buttons = (uint32_t)buttons;
    st.lx = (int16_t)(lx < -32768 ? -32768 : (lx > 32767 ? 32767 : lx));
    st.ly = (int16_t)(ly < -32768 ? -32768 : (ly > 32767 ? 32767 : ly));
    st.rx = (int16_t)(rx < -32768 ? -32768 : (rx > 32767 ? 32767 : rx));
    st.ry = (int16_t)(ry < -32768 ? -32768 : (ry > 32767 ? 32767 : ry));
    st.lt = (int16_t)(lt < 0 ? 0 : (lt > 32767 ? 32767 : lt));
    st.rt = (int16_t)(rt < 0 ? 0 : (rt > 32767 ? 32767 : rt));
    st.hat_x = (int8_t)(hat_x < 0 ? -1 : (hat_x > 0 ? 1 : 0));
    st.hat_y = (int8_t)(hat_y < 0 ? -1 : (hat_y > 0 ? 1 : 0));

    pthread_mutex_lock( &gamepad_lock );
    if ((slot = find_slot_locked( (uint32_t)id )) && slot->shm)
    {
        s = __atomic_load_n( &slot->shm->seq, __ATOMIC_RELAXED );
        __atomic_store_n( &slot->shm->seq, s + 1u, __ATOMIC_RELAXED );
        __atomic_thread_fence( __ATOMIC_RELEASE );
        slot->shm->state = st;
        __atomic_store_n( &slot->shm->seq, s + 2u, __ATOMIC_RELEASE );
        ret = write( slot->eventfd, &one, sizeof(one) );
        (void)ret;
    }
    pthread_mutex_unlock( &gamepad_lock );
}
