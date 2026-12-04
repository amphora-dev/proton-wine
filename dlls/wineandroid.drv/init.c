/*
 * Android driver initialisation functions
 *
 * Copyright 1996, 2013, 2017 Alexandre Julliard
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

#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__

#include "config.h"

#include <fcntl.h>
#include <unistd.h>
#include <stdarg.h>
#include <string.h>
#include <dlfcn.h>
#include <link.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winreg.h"
#include "android.h"
#include "wine/server.h"
#include "wine/debug.h"

/* Java peer of the device side. The Amphora SDK provides it (it is not an
 * Activity there); build with -DWINE_JAVA_CLASS=... for another host. */
#ifndef WINE_JAVA_CLASS
#define WINE_JAVA_CLASS "app/amphora/sdk/internal/driver/WineDriver"
#endif

WINE_DEFAULT_DEBUG_CHANNEL(android);

unsigned int screen_width = 0;
unsigned int screen_height = 0;
RECT virtual_screen_rect = { 0, 0, 0, 0 };

static const unsigned int screen_bpp = 32;  /* we don't support other modes */

static RECT monitor_rc_work;
static int device_init_done;

typedef struct
{
    struct gdi_physdev dev;
} ANDROID_PDEVICE;

static const struct user_driver_funcs android_drv_funcs;


/******************************************************************************
 *           init_monitors
 */
void init_monitors( int width, int height )
{
    static const WCHAR trayW[] = {'S','h','e','l','l','_','T','r','a','y','W','n','d',0};
    UNICODE_STRING name;
    RECT rect;
    HWND hwnd;

    RtlInitUnicodeString( &name, trayW );
    hwnd = NtUserFindWindowEx( 0, 0, &name, NULL, 0 );

    virtual_screen_rect.right = width;
    virtual_screen_rect.bottom = height;
    monitor_rc_work = virtual_screen_rect;

    if (!hwnd || !NtUserIsWindowVisible( hwnd )) return;
    if (!NtUserGetWindowRect( hwnd, &rect, NtUserGetWinMonitorDpi( hwnd, MDT_RAW_DPI ) )) return;
    if (rect.top) monitor_rc_work.bottom = rect.top;
    else monitor_rc_work.top = rect.bottom;
    TRACE( "found tray %p %s work area %s\n", hwnd,
           wine_dbgstr_rect( &rect ), wine_dbgstr_rect( &monitor_rc_work ));

    /* if we're notified from Java thread, update registry */
    if (event_source != -1) NtUserCallNoParam( NtUserCallNoParam_DisplayModeChanged );
}


/* wrapper for NtCreateKey that creates the key recursively if necessary */
static HKEY reg_create_key( const WCHAR *name, ULONG name_len )
{
    UNICODE_STRING nameW = { name_len, name_len, (WCHAR *)name };
    OBJECT_ATTRIBUTES attr;
    NTSTATUS status;
    HANDLE ret;

    attr.Length = sizeof(attr);
    attr.RootDirectory = 0;
    attr.ObjectName = &nameW;
    attr.Attributes = 0;
    attr.SecurityDescriptor = NULL;
    attr.SecurityQualityOfService = NULL;

    status = NtCreateKey( &ret, MAXIMUM_ALLOWED, &attr, 0, NULL, 0, NULL );
    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
    {
        static const WCHAR registry_rootW[] = { '\\','R','e','g','i','s','t','r','y','\\' };
        DWORD pos = 0, i = 0, len = name_len / sizeof(WCHAR);

        /* don't try to create registry root */
        if (len > ARRAY_SIZE(registry_rootW) &&
            !memcmp( name, registry_rootW, sizeof(registry_rootW) ))
            i += ARRAY_SIZE(registry_rootW);

        while (i < len && name[i] != '\\') i++;
        if (i == len) return 0;
        for (;;)
        {
            nameW.Buffer = (WCHAR *)name + pos;
            nameW.Length = (i - pos) * sizeof(WCHAR);
            status = NtCreateKey( &ret, MAXIMUM_ALLOWED, &attr, 0, NULL, 0, NULL );

            if (attr.RootDirectory) NtClose( attr.RootDirectory );
            if (status) return 0;
            if (i == len) break;
            attr.RootDirectory = ret;
            while (i < len && name[i] == '\\') i++;
            pos = i;
            while (i < len && name[i] != '\\') i++;
        }
    }
    return ret;
}


/******************************************************************************
 *           set_screen_dpi
 */
void set_screen_dpi( DWORD dpi )
{
    static const WCHAR dpi_value_name[] = {'L','o','g','P','i','x','e','l','s',0};
    static const WCHAR dpi_key_name[] =
    {
        '\\','R','e','g','i','s','t','r','y',
        '\\','M','a','c','h','i','n','e',
        '\\','S','y','s','t','e','m',
        '\\','C','u','r','r','e','n','t','C','o','n','t','r','o','l','S','e','t',
        '\\','H','a','r','d','w','a','r','e',' ','P','r','o','f','i','l','e','s',
        '\\','C','u','r','r','e','n','t',
        '\\','S','o','f','t','w','a','r','e',
        '\\','F','o','n','t','s'
    };
    HKEY hkey;

    if ((hkey = reg_create_key( dpi_key_name, sizeof(dpi_key_name ))))
    {
        UNICODE_STRING name;
        RtlInitUnicodeString( &name, dpi_value_name );
        NtSetValueKey( hkey, &name, 0, REG_DWORD, &dpi, sizeof(dpi) );
        NtClose( hkey );
    }
}

/**********************************************************************
 *	     fetch_display_metrics
 */
static void fetch_display_metrics(void)
{
    if (event_source != -1) return;  /* for Java threads it will be set when the top view is created */

    SERVER_START_REQ( get_window_rectangles )
    {
        req->handle = wine_server_user_handle( NtUserGetDesktopWindow() );
        req->relative = COORDS_CLIENT;
        if (!wine_server_call( req ))
        {
            screen_width  = reply->window.right;
            screen_height = reply->window.bottom;
        }
    }
    SERVER_END_REQ;

    init_monitors( screen_width, screen_height );
    TRACE( "screen %ux%u\n", screen_width, screen_height );
}


/**********************************************************************
 *           device_init
 *
 * Perform initializations needed upon creation of the first device.
 */
static void device_init(void)
{
    device_init_done = TRUE;
    fetch_display_metrics();
}


/******************************************************************************
 *           create_android_physdev
 */
static ANDROID_PDEVICE *create_android_physdev(void)
{
    ANDROID_PDEVICE *physdev;

    if (!device_init_done) device_init();

    if (!(physdev = calloc( 1, sizeof(*physdev) ))) return NULL;
    return physdev;
}

/**********************************************************************
 *           ANDROID_CreateDC
 */
static BOOL ANDROID_CreateDC( PHYSDEV *pdev, LPCWSTR device, LPCWSTR output, const DEVMODEW *initData )
{
    ANDROID_PDEVICE *physdev = create_android_physdev();

    if (!physdev) return FALSE;

    push_dc_driver( pdev, &physdev->dev, &android_drv_funcs.dc_funcs );
    return TRUE;
}


/**********************************************************************
 *           ANDROID_CreateCompatibleDC
 */
static BOOL ANDROID_CreateCompatibleDC( PHYSDEV orig, PHYSDEV *pdev )
{
    ANDROID_PDEVICE *physdev = create_android_physdev();

    if (!physdev) return FALSE;

    push_dc_driver( pdev, &physdev->dev, &android_drv_funcs.dc_funcs );
    return TRUE;
}


/**********************************************************************
 *           ANDROID_DeleteDC
 */
static BOOL ANDROID_DeleteDC( PHYSDEV dev )
{
    free( dev );
    return TRUE;
}


/***********************************************************************
 *           ANDROID_ChangeDisplaySettings
 */
LONG ANDROID_ChangeDisplaySettings( LPDEVMODEW displays, LPCWSTR primary_name, HWND hwnd, DWORD flags, LPVOID lpvoid )
{
    FIXME( "(%p,%s,%p,0x%08x,%p)\n", displays, debugstr_w(primary_name), hwnd, flags, lpvoid );
    return DISP_CHANGE_SUCCESSFUL;
}


/***********************************************************************
 *           ANDROID_UpdateDisplayDevices
 */
UINT ANDROID_UpdateDisplayDevices( const struct gdi_device_manager *device_manager, void *param )
{
    static const DWORD source_flags = DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE | DISPLAY_DEVICE_VGA_COMPATIBLE;
    struct pci_id pci_id = {0};
    struct gdi_monitor gdi_monitor =
    {
        .rc_monitor = virtual_screen_rect,
        .rc_work = monitor_rc_work,
    };
    const DEVMODEW mode =
    {
        .dmSize = sizeof(mode),
        .dmFields = DM_DISPLAYORIENTATION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                    DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY,
        .dmBitsPerPel = screen_bpp, .dmPelsWidth = screen_width, .dmPelsHeight = screen_height, .dmDisplayFrequency = 60,
    };
    UINT dpi = NtUserGetSystemDpiForProcess( NULL );
    DEVMODEW current = mode;

    device_manager->add_gpu( NULL, &pci_id, NULL, param );
    device_manager->add_source( "Default", source_flags, dpi, param );
    device_manager->add_monitor( &gdi_monitor, param );

    current.dmFields |= DM_POSITION;
    device_manager->add_modes( &current, 1, &mode, param );

    return STATUS_SUCCESS;
}


static const struct user_driver_funcs android_drv_funcs =
{
    .dc_funcs.pCreateCompatibleDC = ANDROID_CreateCompatibleDC,
    .dc_funcs.pCreateDC = ANDROID_CreateDC,
    .dc_funcs.pDeleteDC = ANDROID_DeleteDC,
    .dc_funcs.priority = GDI_PRIORITY_GRAPHICS_DRV,

    .pGetKeyNameText = ANDROID_GetKeyNameText,
    .pMapVirtualKeyEx = ANDROID_MapVirtualKeyEx,
    .pVkKeyScanEx = ANDROID_VkKeyScanEx,
    .pSetCursor = ANDROID_SetCursor,
    .pClipCursor = ANDROID_ClipCursor,
    .pChangeDisplaySettings = ANDROID_ChangeDisplaySettings,
    .pUpdateDisplayDevices = ANDROID_UpdateDisplayDevices,
    .pCreateDesktop = ANDROID_CreateDesktop,
    .pCreateWindow = ANDROID_CreateWindow,
    .pSetDesktopWindow = ANDROID_SetDesktopWindow,
    .pDesktopWindowProc = ANDROID_DesktopWindowProc,
    .pDestroyWindow = ANDROID_DestroyWindow,
    .pProcessEvents = ANDROID_ProcessEvents,
    .pSetCapture = ANDROID_SetCapture,
    .pSetParent = ANDROID_SetParent,
    .pShowWindow = ANDROID_ShowWindow,
    .pWindowMessage = ANDROID_WindowMessage,
    .pWindowPosChanging = ANDROID_WindowPosChanging,
    .pCreateWindowSurface = ANDROID_CreateWindowSurface,
    .pWindowPosChanged = ANDROID_WindowPosChanged,
    .pOpenGLInit = ANDROID_OpenGLInit,
    .pVulkanInit = ANDROID_VulkanInit,
};


static const JNINativeMethod methods[] =
{
    { "wine_desktop_changed", "(II)V", desktop_changed },
    { "wine_config_changed", "(I)V", config_changed },
    { "wine_surface_changed", "(ILandroid/view/Surface;Z)V", surface_changed },
    { "wine_motion_event", "(IIIIII)Z", motion_event },
    { "wine_relative_motion_event", "(IIIIII)Z", relative_motion_event },
    { "wine_keyboard_event", "(IIII)Z", keyboard_event },
    { "wine_gamepad_connect", "(IIIIIILjava/lang/String;)Z", gamepad_connect_jni },
    { "wine_gamepad_disconnect", "(I)V", gamepad_disconnect_jni },
    { "wine_gamepad_update", "(IIIIIIIIII)V", gamepad_update_jni },
    { "wine_init", "()V", wine_init_jni }
};

static const JNINativeMethod optional_methods[] =
{
    { "wine_drain_presents", "([J)I", present_drain_jni }
};

#define DECL_FUNCPTR(f) typeof(f) * p##f = NULL
#define LOAD_FUNCPTR(lib, func) do { \
    if ((p##func = dlsym( lib, #func )) == NULL) \
        { ERR( "can't find symbol %s\n", #func); abort(); return; } \
    } while(0)

DECL_FUNCPTR( __android_log_print );
DECL_FUNCPTR( ANativeWindow_fromSurface );
DECL_FUNCPTR( ANativeWindow_release );
DECL_FUNCPTR( AHardwareBuffer_describe );
DECL_FUNCPTR( AHardwareBuffer_acquire );
DECL_FUNCPTR( AHardwareBuffer_release );
DECL_FUNCPTR( AHardwareBuffer_lock );
DECL_FUNCPTR( AHardwareBuffer_unlock );
DECL_FUNCPTR( AHardwareBuffer_recvHandleFromUnixSocket );
DECL_FUNCPTR( AHardwareBuffer_sendHandleToUnixSocket );
DECL_FUNCPTR( ANativeWindowBuffer_getHardwareBuffer );
DECL_FUNCPTR( ALooper_acquire );
DECL_FUNCPTR( ALooper_forThread );
DECL_FUNCPTR( ALooper_addFd );
DECL_FUNCPTR( ALooper_removeFd );
DECL_FUNCPTR( ALooper_release );
DECL_FUNCPTR( ANativeWindow_acquire );
DECL_FUNCPTR( ANativeWindow_getWidth );
DECL_FUNCPTR( ANativeWindow_getHeight );
DECL_FUNCPTR( AHardwareBuffer_allocate );
DECL_FUNCPTR( AHardwareBuffer_isSupported );
DECL_FUNCPTR( ASurfaceControl_createFromWindow );
DECL_FUNCPTR( ASurfaceControl_acquire );
DECL_FUNCPTR( ASurfaceControl_release );
DECL_FUNCPTR( ASurfaceTransaction_create );
DECL_FUNCPTR( ASurfaceTransaction_delete );
DECL_FUNCPTR( ASurfaceTransaction_apply );
DECL_FUNCPTR( ASurfaceTransaction_reparent );
DECL_FUNCPTR( ASurfaceTransaction_setBuffer );
DECL_FUNCPTR( ASurfaceTransaction_setGeometry );
DECL_FUNCPTR( ASurfaceTransaction_setBufferTransparency );
DECL_FUNCPTR( ASurfaceTransaction_setVisibility );
DECL_FUNCPTR( ASurfaceTransaction_setOnComplete );
DECL_FUNCPTR( ASurfaceTransactionStats_getPreviousReleaseFenceFd );
DECL_FUNCPTR( ASurfaceTransactionStats_getPresentFenceFd );
void (*pASurfaceTransaction_setEnableBackPressure)( ASurfaceTransaction *transaction, ASurfaceControl *surface_control, bool enable );

static void load_android_libs( BOOL host )
{
    void *libnativewindow, *liblog;

    if (!(libnativewindow = dlopen( "libnativewindow.so", RTLD_GLOBAL )))
    {
        ERR( "failed to load libnativewindow.so: %s\n", dlerror() );
        abort();
        return;
    }
    if (!(liblog = dlopen( "liblog.so", RTLD_GLOBAL )))
    {
        ERR( "failed to load liblog.so: %s\n", dlerror() );
        abort();
        return;
    }
    LOAD_FUNCPTR( liblog, __android_log_print );
    LOAD_FUNCPTR( libnativewindow, ANativeWindow_release );
    LOAD_FUNCPTR( libnativewindow, AHardwareBuffer_describe );
    LOAD_FUNCPTR( libnativewindow, AHardwareBuffer_acquire );
    LOAD_FUNCPTR( libnativewindow, AHardwareBuffer_release );
    LOAD_FUNCPTR( libnativewindow, AHardwareBuffer_lock );
    LOAD_FUNCPTR( libnativewindow, AHardwareBuffer_unlock );
    LOAD_FUNCPTR( libnativewindow, AHardwareBuffer_recvHandleFromUnixSocket );
    LOAD_FUNCPTR( libnativewindow, AHardwareBuffer_sendHandleToUnixSocket );
    LOAD_FUNCPTR( libnativewindow, ANativeWindowBuffer_getHardwareBuffer );
    LOAD_FUNCPTR( libnativewindow, ANativeWindow_acquire );
    LOAD_FUNCPTR( libnativewindow, ANativeWindow_getWidth );
    LOAD_FUNCPTR( libnativewindow, ANativeWindow_getHeight );
    LOAD_FUNCPTR( libnativewindow, AHardwareBuffer_allocate );
    LOAD_FUNCPTR( libnativewindow, AHardwareBuffer_isSupported );

    /* libandroid.so pulls in libandroid_runtime.so and the Android Java
     * framework; only load it inside the JVM host process (JNI_OnLoad). */
    if (host)
    {
        void *libandroid;

        if (!(libandroid = dlopen( "libandroid.so", RTLD_GLOBAL )))
        {
            ERR( "failed to load libandroid.so: %s\n", dlerror() );
            abort();
            return;
        }
        LOAD_FUNCPTR( libandroid, ANativeWindow_fromSurface );
        LOAD_FUNCPTR( libandroid, ALooper_acquire );
        LOAD_FUNCPTR( libandroid, ALooper_forThread );
        LOAD_FUNCPTR( libandroid, ALooper_addFd );
        LOAD_FUNCPTR( libandroid, ALooper_removeFd );
        LOAD_FUNCPTR( libandroid, ALooper_release );
        LOAD_FUNCPTR( libandroid, ASurfaceControl_createFromWindow );
        LOAD_FUNCPTR( libandroid, ASurfaceControl_acquire );
        LOAD_FUNCPTR( libandroid, ASurfaceControl_release );
        LOAD_FUNCPTR( libandroid, ASurfaceTransaction_create );
        LOAD_FUNCPTR( libandroid, ASurfaceTransaction_delete );
        LOAD_FUNCPTR( libandroid, ASurfaceTransaction_apply );
        LOAD_FUNCPTR( libandroid, ASurfaceTransaction_reparent );
        LOAD_FUNCPTR( libandroid, ASurfaceTransaction_setBuffer );
        LOAD_FUNCPTR( libandroid, ASurfaceTransaction_setGeometry );
        LOAD_FUNCPTR( libandroid, ASurfaceTransaction_setBufferTransparency );
        LOAD_FUNCPTR( libandroid, ASurfaceTransaction_setVisibility );
        LOAD_FUNCPTR( libandroid, ASurfaceTransaction_setOnComplete );
        LOAD_FUNCPTR( libandroid, ASurfaceTransactionStats_getPreviousReleaseFenceFd );
        LOAD_FUNCPTR( libandroid, ASurfaceTransactionStats_getPresentFenceFd );
        pASurfaceTransaction_setEnableBackPressure = dlsym( libandroid, "ASurfaceTransaction_setEnableBackPressure" );
    }
}

#undef DECL_FUNCPTR
#undef LOAD_FUNCPTR

NTSTATUS __wine_unix_lib_init(void)
{
    pthread_mutexattr_t attr;

    load_android_libs( FALSE );

    pthread_mutexattr_init( &attr );
    pthread_mutexattr_settype( &attr, PTHREAD_MUTEX_RECURSIVE );
    pthread_mutex_init( &win_data_mutex, &attr );
    pthread_mutexattr_destroy( &attr );

    __wine_set_user_driver( &android_drv_funcs, WINE_GDI_DRIVER_VERSION );
    return STATUS_SUCCESS;
}

jint JNI_OnLoad( JavaVM *vm, void *reserved )
{
    JNIEnv *env;
    jclass class;

    load_android_libs( TRUE );

    if ((*vm)->AttachCurrentThread( vm, &env, NULL ) != JNI_OK) return JNI_ERR;
    if (!(class = (*env)->FindClass( env, WINE_JAVA_CLASS ))) return JNI_ERR;
    (*env)->RegisterNatives( env, class, methods, ARRAY_SIZE( methods ));
    for (unsigned int i = 0; i < ARRAY_SIZE( optional_methods ); i++)
    {
        if ((*env)->RegisterNatives( env, class, &optional_methods[i], 1 ) < 0)
            (*env)->ExceptionClear( env );
    }
    (*env)->DeleteLocalRef( env, class );
    return JNI_VERSION_1_6;
}

/* Proton ntdll only dlsyms __wine_unix_call_funcs (no upstream __wine_unix_lib_init
 * auto-call). Index 0 is invoked from DllMain via WINE_UNIX_CALL(0). */
static NTSTATUS androiddrv_unix_init( void *args )
{
    return __wine_unix_lib_init();
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    androiddrv_unix_init,
};

#ifdef _WIN64
const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    androiddrv_unix_init,
};
#endif /* _WIN64 */
