/*
 * Win32 Vulkan display and linear Venus scanout.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Only for linear, non-dedicated OPAQUE_WIN32 allocations. Venera must
 * finish producing pixels before FLUSH and fence reuse on its response.
 * The renderer export ABI does not supply a producer semaphore. This
 * synchronous path cannot substitute for one with asynchronous producers.
 * The command queue serializes all Vulkan calls. The UI thread only pumps
 * its HWND, including while WSI calls synchronously dispatch messages.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "ui/console.h"
#include "trace.h"
#include "ui/win32-vulkan.h"
#include "system/runstate.h"
#include "system/system.h"
#include <epoxy/gl.h>
#include <epoxy/wgl.h>
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include "qemu/event_notifier.h"
#include "qemu/main-loop.h"
#include "ui/input.h"
#include "ui/kbd-state.h"
#include "standard-headers/linux/input-event-codes.h"

#define WV_FUNCS(F) \
    F(GetDeviceProcAddr) F(MapMemory) F(UnmapMemory) F(CreateInstance) F(DestroyInstance) F(EnumeratePhysicalDevices) \
    F(GetPhysicalDeviceProperties2) F(GetPhysicalDeviceMemoryProperties) \
    F(GetPhysicalDeviceQueueFamilyProperties) F(GetPhysicalDeviceFormatProperties) \
    F(GetPhysicalDeviceExternalBufferProperties) F(CreateDevice) F(DestroyDevice) \
    F(GetDeviceQueue) F(CreateBuffer) F(DestroyBuffer) F(GetBufferMemoryRequirements2) \
    F(AllocateMemory) F(FreeMemory) F(BindBufferMemory) F(CreateCommandPool) \
    F(DestroyCommandPool) F(AllocateCommandBuffers) F(ResetCommandPool) \
    F(BeginCommandBuffer) F(EndCommandBuffer) F(CmdPipelineBarrier) \
    F(CmdCopyBufferToImage) F(CmdBlitImage) F(CmdClearColorImage) \
    F(QueueSubmit) F(QueueWaitIdle) \
    F(CreateFence) F(DestroyFence) F(ResetFences) F(WaitForFences) \
    F(CreateSemaphore) F(DestroySemaphore) \
    F(CreateWin32SurfaceKHR) F(DestroySurfaceKHR) F(GetPhysicalDeviceSurfaceSupportKHR) \
    F(GetPhysicalDeviceSurfaceCapabilitiesKHR) F(GetPhysicalDeviceSurfaceFormatsKHR) \
    F(CreateSwapchainKHR) F(DestroySwapchainKHR) F(GetSwapchainImagesKHR) \
    F(AcquireNextImageKHR) F(QueuePresentKHR) F(CreateImage) F(DestroyImage) \
    F(GetImageMemoryRequirements) F(BindImageMemory)

struct WinVkBuffer {
    VkBuffer vk_buffer;
    VkDeviceMemory vk_memory;
    uint64_t allocation;
    QLIST_ENTRY(WinVkBuffer) next;
    WinVk **owner;
    WinVkBuffer **slot;
};

static WinVk *primary;

struct WinVk {
    HMODULE dll;
#define WV_FIELD(fn) PFN_vk##fn fn;
    WV_FUNCS(WV_FIELD)
#undef WV_FIELD
    uint8_t uuid[16], driver[16];
    unsigned refs, family;
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkDevice dev;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence acquired;
    HWND hwnd;
    HANDLE thread;
    QemuConsole *con;
    struct WinVkWindow *window;
    DisplayWin32VulkanResize resize;
    bool seamless, auto_recapture;
    VkSurfaceKHR surface;
    VkSwapchainKHR swap;
    bool suboptimal;
    VkExtent2D extent;
    VkImage *images;
    VkSemaphore *rendered;
    uint32_t semaphores;
    VkImage staging;
    VkDeviceMemory memory;
    uint32_t width, height;
    VkFormat format;
    DisplayChangeListener dcl;
    DisplayGLCtx dgc;
    void (*cleanup)(void *);
    void *opaque;
    DisplaySurface *fb;
    HDC dc;
    HGLRC root;
    WinVkBuffer upload;
    void *mapped;
    bool dirty, blob, failed;
    GLuint tex, read_fb, draw_fb, shared_tex, gl_memory;
    uint32_t x, y, w, h;
    bool top;
    VkImage shared;
    VkDeviceMemory shared_mem;
    HANDLE external;
    uint32_t shared_w, shared_h;
    VkSemaphore ready, done;
    GLuint gl_ready, gl_done;
    bool pending;
    VkFence submitted;
    QLIST_HEAD(, WinVkBuffer) imports;
};

#define WV_TYPE(t) .sType = VK_STRUCTURE_TYPE_##t
#define WV_CHECK(x) do { \
    VkResult _result = (x); \
    if (_result != VK_SUCCESS) { \
        error_report("winq-vk: %s returned %d", #x, _result); \
        return false; \
    } \
} while (0)
#define WV_HANDLE VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT

/* WSI may send synchronous messages while QEMU holds the BQL. The HWND
 * thread only copies events into a single-producer FIFO. No QEMU device or
 * console pointers cross the FIFO. A stalled window can outlive the GPU. */
typedef struct WinVkEvent {
    UINT msg;
    unsigned grab_id;
    WPARAM wp;
    LPARAM lp;
    RECT image;
    bool absolute;
} WinVkEvent;

enum {
    WV_MOUSE_MODE = WM_APP + 8,
    WV_CURSOR,
    WV_RESET_INPUT,
};

enum {
    WV_CLOSE_REQUEST = 1,
    WV_UNEXPECTED_QUIT,
    WV_MESSAGE_ERROR,
};

typedef struct WinVkWindow {
    HANDLE ready;
    HWND hwnd;
    LONG complete, refs;
    EventNotifier notify;
    WinVkEvent fifo[256];
    unsigned head, tail;
    bool overflow;
    bool native;
    DisplayWin32VulkanResize resize;
    LONG redraw, close;
    DWORD pump_error;

    /* DCL to HWND. Hold this lock only while swapping plain data. */
    SRWLOCK cursor_lock;
    QEMUCursor *pending_shape;
    POINT pending_position;
    unsigned pending_grab;
    bool pending_visible, cursor_posted, pending_motion;

    uint64_t guest_size, client_size; /* atomic pairs of physical pixels */

    /* HWND thread only */
    SIZE fitted_guest;
    bool manual_size;
    bool teardown, fullscreen, raw_positioned, raw_virtual;
    bool running, absolute, armed, grabbed, raw;
    bool seamless, auto_recapture, reenter, tracked;
    unsigned grab_id;
    DWORD grab_time;
    unsigned held;
    RECT clip;
    POINT anchor, position;
    QEMUCursor *shape;
    bool visible;
    SIZE sprite_size;
    HCURSOR sprite;
    HANDLE raw_device;
    POINT raw_point;
    unsigned modifiers, pending_modifiers;
    WINDOWPLACEMENT restored;

    /* QEMU main loop only */
    unsigned motion_grab; /* grab that sent the last relative input */
    uint64_t last_client_size;
    QemuConsole *con;
    QKbdState *kbd;
    VMChangeStateEntry *vmstate;
    Notifier mouse_mode;
    uint32_t buttons;
    int wheel_x, wheel_y;
    bool guest_absolute;
} WinVkWindow;

static uint64_t wv_pack_size(uint32_t width, uint32_t height)
{
    return (uint64_t)width << 32 | height;
}

static SIZE wv_guest_size(WinVkWindow *w)
{
    uint64_t size = qatomic_read(&w->guest_size);

    return (SIZE){ size >> 32, (uint32_t)size };
}

/* Same half-open pixel bounds for the blit, input, clip and guest cursor. */
static RECT wv_image_rect(SIZE guest, int width, int height)
{
    int x, y, cx = width, cy = height;

    if (width <= 0 || height <= 0 || guest.cx <= 0 || guest.cy <= 0) {
        return (RECT){ 0 };
    }
    if ((int64_t)width * guest.cy > (int64_t)height * guest.cx) {
        cx = MAX(1, MulDiv(height, guest.cx, guest.cy));
    } else {
        cy = MAX(1, MulDiv(width, guest.cy, guest.cx));
    }
    x = (width - cx) / 2;
    y = (height - cy) / 2;
    return (RECT){ x, y, x + cx, y + cy };
}

static RECT wv_viewport(WinVkWindow *w, int width, int height)
{
    return wv_image_rect(wv_guest_size(w), width, height);
}

/* Geometry must survive input FIFO overflow and guest pause/resume. */
static void wv_apply_ui_size(WinVkWindow *w)
{
    uint64_t size = qatomic_read(&w->client_size);

    if (size == w->last_client_size || !primary || primary->window != w ||
        !primary->dcl.ds) {
        return;
    }
    w->last_client_size = size;
    qemu_console_listener_set_refresh(&primary->dcl,
                                      size ? GUI_REFRESH_INTERVAL_DEFAULT : 500);
    /* Zero geometry disables the output in virtio-gpu. */
    if (size && w->resize == DISPLAY_WIN32_VULKAN_RESIZE_HOST) {
        QemuUIInfo info = { .width = size >> 32, .height = (uint32_t)size };

        if (qemu_console_set_ui_info(w->con, &info, true) == 0) {
            qemu_log_mask(LOG_GUEST_ERROR, "winq-vk: ui-info=%ux%u\n",
                          info.width, info.height);
        }
    }
}

static void wv_unref_window(WinVkWindow *w)
{
    if (!InterlockedDecrement(&w->refs)) {
        event_notifier_cleanup(&w->notify);
        CloseHandle(w->ready);
        g_free(w->pending_shape);
        g_free(w->shape);
        g_free(w);
    }
}

static void wv_buttons(WinVkWindow *w, uint32_t state)
{
    static uint32_t map[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT] = MK_LBUTTON,
        [INPUT_BUTTON_MIDDLE] = MK_MBUTTON,
        [INPUT_BUTTON_RIGHT] = MK_RBUTTON,
        [INPUT_BUTTON_SIDE] = MK_XBUTTON1,
        [INPUT_BUTTON_EXTRA] = MK_XBUTTON2,
    };

    qemu_input_update_buttons(w->con, map, w->buttons, state);
    w->buttons = state;
}

static void wv_lift_mouse(WinVkWindow *w)
{
    if (w->buttons) {
        wv_buttons(w, 0);
        qemu_input_event_sync();
    }
    w->wheel_x = w->wheel_y = 0;
}

static void wv_lift(WinVkWindow *w)
{
    qkbd_state_lift_all_keys(w->kbd);
    wv_lift_mouse(w);
}

static void wv_reset_input(WinVkWindow *w)
{
    unsigned tail;

    qatomic_xchg(&w->overflow, false);
    tail = qatomic_load_acquire(&w->tail);
    qatomic_store_release(&w->head, tail);
    wv_lift(w);
}

static void wv_mouse_mode(Notifier *notifier, void *data)
{
    WinVkWindow *w = container_of(notifier, WinVkWindow, mouse_mode);

    /* Handler activation may run on an I/O thread. */
    event_notifier_set(&w->notify);
}

static void wv_vm_state(void *opaque, bool running, RunState state)
{
    WinVkWindow *w = opaque;
    bool live = runstate_is_live(state);

    if (live) {
        /*
         * Input is live again. Discard paused events before releasing
         * the keys and buttons the guest saw before the stop.
         */
        wv_reset_input(w);
    }
    w->guest_absolute = qemu_input_is_absolute(w->con);
    PostMessageW(w->hwnd, WV_MOUSE_MODE, live, w->guest_absolute);
}

static void wv_wheel(WinVkWindow *w, bool horizontal, int delta)
{
    int *pending = horizontal ? &w->wheel_x : &w->wheel_y;

    *pending += delta;
    while (abs(*pending) >= WHEEL_DELTA) {
        InputButton button;

        if (horizontal) {
            button = *pending > 0 ? INPUT_BUTTON_WHEEL_RIGHT :
                                    INPUT_BUTTON_WHEEL_LEFT;
        } else {
            button = *pending > 0 ? INPUT_BUTTON_WHEEL_UP :
                                    INPUT_BUTTON_WHEEL_DOWN;
        }
        *pending += *pending > 0 ? -WHEEL_DELTA : WHEEL_DELTA;
        qemu_input_queue_btn(w->con, button, true);
        qemu_input_event_sync();
        qemu_input_queue_btn(w->con, button, false);
        qemu_input_event_sync();
    }
}

static void wv_drain(EventNotifier *notify)
{
    WinVkWindow *w = container_of(notify, WinVkWindow, notify);
    unsigned tail;
    LONG reason;
    bool absolute;

    event_notifier_test_and_clear(notify);
    reason = InterlockedExchange(&w->close, 0);
    if (reason == WV_CLOSE_REQUEST) {
        qemu_system_powerdown_request();
    } else if (reason) {
        if (reason == WV_MESSAGE_ERROR) {
            error_report("winq-vk: GetMessageW failed (%lu)", w->pump_error);
        } else {
            error_report("winq-vk: unexpected WM_QUIT");
        }
        if (primary && primary->window == w) {
            primary->failed = true;
        }
        qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_HOST_UI,
                                               EXIT_FAILURE);
        return;
    }
    wv_apply_ui_size(w);
    if (!runstate_is_live(runstate_get())) {
        /* QEMU would drop releases while stopped. Keep our state intact. */
        return;
    }
    absolute = qemu_input_is_absolute(w->con);
    if (w->guest_absolute != absolute) {
        wv_lift_mouse(w);
        w->guest_absolute = absolute;
        PostMessageW(w->hwnd, WV_MOUSE_MODE, true, w->guest_absolute);
    }
    tail = qatomic_load_acquire(&w->tail);
    while (w->head != tail) {
        WinVkEvent e = w->fifo[w->head];

        qatomic_store_release(&w->head, (w->head + 1) % ARRAY_SIZE(w->fifo));
        switch (e.msg) {
        case WM_INPUT:
            if (!w->guest_absolute) {
                w->motion_grab = e.grab_id;
                qemu_input_queue_rel(w->con, INPUT_AXIS_X, (int)e.wp);
                qemu_input_queue_rel(w->con, INPUT_AXIS_Y, (int)e.lp);
            }
            break;
        case WM_KILLFOCUS:
            wv_lift(w);
            continue;
        case WM_CAPTURECHANGED:
            wv_lift_mouse(w);
            continue;
        case WM_KEYDOWN:
            /* A held key must not restart after losing focus or pausing. */
            if ((HIWORD(e.lp) & KF_REPEAT) &&
                !qkbd_state_key_get(w->kbd, e.wp)) {
                continue;
            }
            /* Ctrl+Alt+End sends one Delete stroke, even if End repeats. */
            if (e.wp == KEY_END &&
                qkbd_state_modifier_get(w->kbd, QKBD_MOD_CTRL) &&
                (qkbd_state_modifier_get(w->kbd, QKBD_MOD_ALT) ||
                 qkbd_state_modifier_get(w->kbd, QKBD_MOD_ALTGR))) {
                if (!(HIWORD(e.lp) & KF_REPEAT) &&
                    !qkbd_state_key_get(w->kbd, KEY_DELETE)) {
                    qkbd_state_key_event(w->kbd, KEY_DELETE, true);
                    qkbd_state_key_event(w->kbd, KEY_DELETE, false);
                }
                continue;
            }
            /* Windows may combine typematic repeats into one message. */
            for (unsigned i = 0; i < CLAMP(LOWORD(e.lp), 1, ARRAY_SIZE(w->fifo)); i++) {
                qkbd_state_key_event(w->kbd, e.wp, true);
            }
            continue;
        case WM_KEYUP:
            /* Windows can report Print Screen only on release. */
            if (e.wp == KEY_SYSRQ && !qkbd_state_key_get(w->kbd, e.wp)) {
                qkbd_state_key_event(w->kbd, e.wp, true);
            }
            qkbd_state_key_event(w->kbd, e.wp, false);
            continue;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            if (e.absolute == w->guest_absolute) {
                wv_wheel(w, e.msg == WM_MOUSEHWHEEL,
                         GET_WHEEL_DELTA_WPARAM(e.wp));
            }
            continue;
        case WM_MOUSEMOVE:
            if (e.absolute != w->guest_absolute) {
                continue;
            }
            if (e.absolute && !IsRectEmpty(&e.image)) {
                int x = (short)LOWORD(e.lp) - e.image.left;
                int y = (short)HIWORD(e.lp) - e.image.top;
                int xmax = e.image.right - e.image.left - 1;
                int ymax = e.image.bottom - e.image.top - 1;

                qemu_input_queue_abs(w->con, INPUT_AXIS_X,
                                     CLAMP(x, 0, xmax), 0, xmax);
                qemu_input_queue_abs(w->con, INPUT_AXIS_Y,
                                     CLAMP(y, 0, ymax), 0, ymax);
            }
            wv_buttons(w, e.wp);
            break;
        }
        qemu_input_event_sync();
    }
    if (qatomic_read(&w->overflow)) {
        /* Discard any remaining input after a possibly lost release. */
        wv_reset_input(w);
    }
}

static RECT wv_mouse_rect(WinVkWindow *w, HWND hwnd)
{
    RECT r = { 0 };

    GetClientRect(hwnd, &r);
    return wv_viewport(w, r.right, r.bottom);
}

static void wv_post(WinVkWindow *w, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    unsigned next = (w->tail + 1) % ARRAY_SIZE(w->fifo);

    if (next == qatomic_load_acquire(&w->head)) {
        if (!qatomic_xchg(&w->overflow, true)) {
            PostMessageW(hwnd, WV_RESET_INPUT, 0, 0);
        }
    } else {
        WinVkEvent *e = &w->fifo[w->tail];
        *e = (WinVkEvent){ .msg = msg, .wp = wp, .lp = lp };
        e->grab_id = w->grab_id;
        e->absolute = w->absolute;
        if (w->absolute && msg == WM_MOUSEMOVE) {
            e->image = wv_mouse_rect(w, hwnd);
        }
        qatomic_store_release(&w->tail, next);
    }
    event_notifier_set(&w->notify);
}

/*
 * Raw Input owns relative motion only. Legacy messages supply the guest
 * tablet position, buttons and wheels, even for absolute raw devices.
 */
static void wv_relative(WinVkWindow *w, HWND hwnd, int dx, int dy);

/* Drop messages queued up to and including the grab, as SDL does for a
 * warp. Stop comparing ticks once the input queue has crossed the boundary. */
static bool wv_new_motion(WinVkWindow *w)
{
    if (w->grab_time && (LONG)(GetMessageTime() - w->grab_time) <= 0) {
        return false;
    }
    w->grab_time = 0;
    return true;
}

static void wv_raw_motion(WinVkWindow *w, HWND hwnd, const RAWINPUT *data)
{
    const RAWMOUSE *mouse = &data->data.mouse;
    int dx = mouse->lLastX, dy = mouse->lLastY;

    if (!wv_new_motion(w)) {
        return;
    }
    if (mouse->usFlags & MOUSE_MOVE_ABSOLUTE) {
        bool virt = mouse->usFlags & MOUSE_VIRTUAL_DESKTOP;
        int width = GetSystemMetrics(virt ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
        int height = GetSystemMetrics(virt ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
        POINT point = {
            MulDiv(dx, width - 1, USHRT_MAX),
            MulDiv(dy, height - 1, USHRT_MAX),
        };

        if (virt) {
            point.x += GetSystemMetrics(SM_XVIRTUALSCREEN);
            point.y += GetSystemMetrics(SM_YVIRTUALSCREEN);
        }
        /* A remote absolute device can echo the new clip position. */
        if (point.x == w->anchor.x && point.y == w->anchor.y) {
            w->raw_positioned = false;
            return;
        }
        if (w->raw_positioned && data->header.hDevice == w->raw_device &&
            virt == w->raw_virtual) {
            dx = point.x - w->raw_point.x;
            dy = point.y - w->raw_point.y;
        } else {
            dx = dy = 0;
        }
        w->raw_device = data->header.hDevice;
        w->raw_virtual = virt;
        w->raw_point = point;
        w->raw_positioned = true;
    } else if (dx || dy) {
        w->raw_positioned = false;
    }
    if (dx || dy) {
        wv_relative(w, hwnd, dx, dy);
    }
}

static void wv_reset_keys(WinVkWindow *w);
static void wv_flush_modifiers(WinVkWindow *w, HWND hwnd);

#include "win32-vulkan-mouse.c.inc"

/* PMv2 gives us the actual frame and caption at this window's DPI. */
static RECT wv_fit_window(SIZE guest, RECT outer, RECT client, RECT work)
{
    int frame_w = (outer.right - outer.left) - (client.right - client.left);
    int frame_h = (outer.bottom - outer.top) - (client.bottom - client.top);
    int width = MIN(guest.cx, work.right - work.left - frame_w);
    int height = MIN(guest.cy, work.bottom - work.top - frame_h);
    RECT image = wv_image_rect(guest, width, height);
    int x, y;

    if (IsRectEmpty(&image)) {
        return (RECT){ 0 };
    }
    width = image.right - image.left + frame_w;
    height = image.bottom - image.top + frame_h;
    x = CLAMP(outer.left, work.left, work.right - width);
    y = CLAMP(outer.top, work.top, work.bottom - height);
    return (RECT){ x, y, x + width, y + height };
}

enum { WV_RESIZE_TIMER = 1 };

static void wv_resize_guest(WinVkWindow *w, HWND hwnd, bool settled)
{
    MONITORINFO mi = { .cbSize = sizeof(mi) };
    SIZE guest = wv_guest_size(w);
    RECT outer, client, target;

    if (!w->native || w->resize != DISPLAY_WIN32_VULKAN_RESIZE_GUEST ||
        guest.cx <= 0 || guest.cy <= 0 ||
        (guest.cx == w->fitted_guest.cx && guest.cy == w->fitted_guest.cy) ||
        w->fullscreen || IsZoomed(hwnd) || IsIconic(hwnd)) {
        return;
    }
    /* Restart the same timer for transient modes. A return to the last
     * stable guest size preserves any manual window adjustment. */
    if (!settled && SetTimer(hwnd, WV_RESIZE_TIMER, 100, NULL)) {
        return;
    }
    if (!GetWindowRect(hwnd, &outer) || !GetClientRect(hwnd, &client) ||
        !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
                         &mi)) {
        return;
    }
    target = wv_fit_window(guest, outer, client, mi.rcWork);
    if (IsRectEmpty(&target)) {
        return;
    }
    /* SetWindowPos can synchronously reenter WM_SIZE. */
    w->fitted_guest = guest;
    w->manual_size = false;
    if (!EqualRect(&outer, &target)) {
        SetWindowPos(hwnd, NULL, target.left, target.top,
                     target.right - target.left, target.bottom - target.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

/* Moving a borderless window between monitors need not change the DPI. */
static void wv_align_fullscreen(HWND hwnd, const RECT *suggestion)
{
    MONITORINFO mi = { .cbSize = sizeof(mi) };
    RECT outer, *r = &mi.rcMonitor;
    HMONITOR monitor;

    if (IsIconic(hwnd) || !GetWindowRect(hwnd, &outer)) {
        return;
    }
    monitor = MonitorFromRect(suggestion ? suggestion : &outer,
                              MONITOR_DEFAULTTONEAREST);
    if (GetMonitorInfoW(monitor, &mi) && !EqualRect(&outer, r)) {
        SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left,
                     r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

#include "win32-vulkan-keyboard.c.inc"

static LRESULT CALLBACK wv_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    WinVkWindow *w = (WinVkWindow *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    if (!w && msg != WM_NCCREATE) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    switch (msg) {
    case WM_NCCREATE:
        w = ((CREATESTRUCTW *)lp)->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)w);
        break;
    case WM_SIZING:
        w->fitted_guest = wv_guest_size(w);
        w->manual_size = true;
        break;
    case WM_SIZE: {
        RECT client;
        uint64_t size = 0;

        if (wp != SIZE_MINIMIZED && GetClientRect(hwnd, &client) &&
            client.right > 0 && client.bottom > 0) {
            size = wv_pack_size(client.right, client.bottom);
        }
        if (w->native && size != qatomic_read(&w->client_size)) {
            qatomic_set(&w->client_size, size);
            event_notifier_set(&w->notify);
        }
        InterlockedExchange(&w->redraw, 1);
        wv_reclip(w, hwnd);
        if (wp == SIZE_RESTORED) {
            wv_resize_guest(w, hwnd, false);
        }
        break;
    }
    case WM_PAINT:
        if (GetUpdateRect(hwnd, NULL, FALSE)) {
            InterlockedExchange(&w->redraw, 1);
        }
        break;
    case WM_DISPLAYCHANGE:
        w->raw_positioned = false;
        InterlockedExchange(&w->redraw, 1);
        /* fall through */
    case WM_MOVE:
        if (w->fullscreen) {
            wv_align_fullscreen(hwnd, NULL);
        }
        wv_reclip(w, hwnd);
        break;
    case WM_DPICHANGED: {
        RECT *r = (RECT *)lp;

        if (!w->manual_size) {
            w->fitted_guest = (SIZE){ 0 };
        }
        if (w->fullscreen) {
            wv_align_fullscreen(hwnd, r);
        } else {
            SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left,
                         r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        InterlockedExchange(&w->redraw, 1);
        wv_reclip(w, hwnd);
        wv_resize_guest(w, hwnd, false);
        return 0;
    }
    case WM_APP + 2:
        /* A different scanout aspect can move the bars without WM_SIZE. */
        w->grab_id++;
        w->tracked = false;
        wv_reclip(w, hwnd);
        wv_resize_guest(w, hwnd, false);
        return 0;
    case WM_TIMER:
        if (wp == WV_RESIZE_TIMER) {
            KillTimer(hwnd, WV_RESIZE_TIMER);
            wv_resize_guest(w, hwnd, true);
            return 0;
        }
        break;
    case WM_INPUT: {
        RAWINPUT data;
        UINT size = sizeof(data);
        if (w->grabbed && w->raw && GetFocus() == hwnd &&
            GET_RAWINPUT_CODE_WPARAM(wp) == RIM_INPUT &&
            GetRawInputData((HRAWINPUT)lp, RID_INPUT, &data, &size,
                            sizeof(data.header)) == sizeof(data) &&
            data.header.dwType == RIM_TYPEMOUSE) {
            wv_raw_motion(w, hwnd, &data);
        }
        break;
    }
    case WM_CLOSE:
        if (w->native) {
            wv_reset_host(w, hwnd);
            InterlockedCompareExchange(&w->close, WV_CLOSE_REQUEST, 0);
            event_notifier_set(&w->notify);
            return 0;
        }
        /* The next FLUSH retires the surface before replacing this HWND. */
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_APP + 1: {
        MONITORINFO mi = { .cbSize = sizeof(mi) };
        RECT *r = &mi.rcMonitor;
        HMONITOR monitor;

        if (IsIconic(hwnd)) {
            return 0;
        }
        if (!w->fullscreen) {
            monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            w->restored.length = sizeof(w->restored);
            if (!GetWindowPlacement(hwnd, &w->restored) ||
                !GetMonitorInfoW(monitor, &mi) ||
                !SetWindowLongPtrW(hwnd, GWL_STYLE, WS_VISIBLE | WS_POPUP)) {
                return 0;
            }
            w->reenter = false;
            w->fullscreen = true;
            if (SetWindowPos(hwnd, HWND_TOP, r->left, r->top, r->right - r->left,
                             r->bottom - r->top, SWP_FRAMECHANGED)) {
                return 0;
            }
        }
        w->fullscreen = false;
        SetWindowLongPtrW(hwnd, GWL_STYLE, WS_VISIBLE | WS_OVERLAPPEDWINDOW);
        /* Restore both the show state and the normal window bounds. */
        SetWindowPlacement(hwnd, &w->restored);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE |
                     SWP_NOZORDER | SWP_NOACTIVATE);
        wv_resize_guest(w, hwnd, false);
        return 0;
    }
    case WM_APP:
        w->teardown = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        wv_reset_host(w, hwnd);
        wv_drop_sprite(w);
        PostQuitMessage(0);
        return 0;
    case WV_MOUSE_MODE:
        w->running = wp;
        if (!w->running) {
            wv_reset_host(w, hwnd);
        } else if (w->absolute != lp) {
            wv_ungrab(w, hwnd);
        }
        w->absolute = lp;
        wv_set_cursor(w, hwnd);
        return 0;
    case WV_CURSOR:
        wv_apply_cursor(w, hwnd);
        return 0;
    case WV_RESET_INPUT:
    case WM_KILLFOCUS:
        wv_reset_host(w, hwnd);
        return 0;
    case WM_SETFOCUS:
        wv_set_cursor(w, hwnd);
        break;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            wv_set_cursor(w, hwnd);
            return TRUE;
        }
        break;
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
        wv_ungrab(w, hwnd);
        break;
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_MOUSEMOVE:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        wv_mouse(w, hwnd, msg, wp, lp);
        return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP;
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_KEYDOWN:
    case WM_KEYUP:
        return wv_key(w, hwnd, msg, wp, lp);
    case WM_SYSCHAR:
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* Vulkan queries the client area on the submitting thread. Both threads
 * must see the same physical pixels, including after a monitor change. */
static void wv_set_dpi(void)
{
    typedef DPI_AWARENESS_CONTEXT (WINAPI *DpiFn)(DPI_AWARENESS_CONTEXT);
    DpiFn dpi = (DpiFn)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                              "SetThreadDpiAwarenessContext");

    if (dpi) {
        dpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
}

static DWORD WINAPI wv_pump(void *opaque)
{
    WinVkWindow *w = opaque;
    WNDCLASSEXW wc = {
        .cbSize = sizeof(wc),
        .style = CS_OWNDC, .lpfnWndProc = wv_proc, .hInstance = GetModuleHandleW(NULL),
        .hCursor = LoadCursor(NULL, IDC_ARROW),
        .lpszClassName = L"WINQ-Vulkan",
    };
    MSG msg;
    HWND hwnd = NULL;

    wv_set_dpi();
    wc.hIcon = LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                          GetSystemMetrics(SM_CXICON),
                          GetSystemMetrics(SM_CYICON), LR_SHARED);
    wc.hIconSm = LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                            GetSystemMetrics(SM_CXSMICON),
                            GetSystemMetrics(SM_CYSMICON), LR_SHARED);
    if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        hwnd = CreateWindowExW(0, wc.lpszClassName, L"WINQ Vulkan",
                               WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT,
                               CW_USEDEFAULT, 960, 640, NULL, NULL, wc.hInstance,
                               w);
    }
    if (hwnd) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)wc.hIcon);
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)wc.hIconSm);
    }
    w->hwnd = hwnd;
    if (InterlockedExchange(&w->complete, 1)) {
        /* Creator timed out before this window became ready. */
        if (hwnd) {
            DestroyWindow(hwnd);
        }
    } else {
        SetEvent(w->ready);
        while (hwnd) {
            BOOL rc = GetMessageW(&msg, NULL, 0, 0);

            if (rc > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                continue;
            }
            if (w->teardown) {
                break;
            }
            if (w->native) {
                LONG reason = WV_UNEXPECTED_QUIT;

                if (rc < 0) {
                    w->pump_error = GetLastError();
                    reason = WV_MESSAGE_ERROR;
                }
                w->running = false;
                wv_reset_host(w, hwnd);
                InterlockedExchange(&w->close, reason);
                event_notifier_set(&w->notify);
                /* A live WSI surface still needs its HWND until WM_APP. */
                if (rc == 0 && IsWindow(hwnd)) {
                    continue;
                }
            }
            DestroyWindow(hwnd);
            break;
        }
    }
    wv_unref_window(w);
    return 0;
}

static void wv_drop_swap(WinVk *s)
{
    if (s->swap) {
        s->QueueWaitIdle(s->queue);
    }
    while (s->semaphores) {
        s->DestroySemaphore(s->dev, s->rendered[--s->semaphores], NULL);
    }
    g_clear_pointer(&s->rendered, g_free);
    if (s->swap) {
        s->DestroySwapchainKHR(s->dev, s->swap, NULL);
        s->swap = NULL;
    }
    g_clear_pointer(&s->images, g_free);
}

static void wv_drop_window(WinVk *s)
{
    if (s->window) {
        if (s->window->mouse_mode.notify) {
            qemu_remove_mouse_mode_change_notifier(&s->window->mouse_mode);
            PostMessageW(s->hwnd, WV_MOUSE_MODE, false, false);
        }
        qemu_del_vm_change_state_handler(s->window->vmstate);
        event_notifier_set_handler(&s->window->notify, NULL);
        if (runstate_is_live(runstate_get())) {
            wv_lift(s->window);
        }
        qkbd_state_free(s->window->kbd);
        s->window->kbd = NULL;
        s->window->con = NULL;
        g_clear_pointer(&s->window, wv_unref_window);
    }
    wv_drop_swap(s);
    if (s->surface) {
        s->DestroySurfaceKHR(s->instance, s->surface, NULL);
        s->surface = NULL;
    }
    if (s->thread) {
        if (s->hwnd && WaitForSingleObject(s->thread, 0) == WAIT_TIMEOUT &&
            GetWindowThreadProcessId(s->hwnd, NULL) == GetThreadId(s->thread)) {
            PostMessageW(s->hwnd, WM_APP, 0, 0);
        }
        if (WaitForSingleObject(s->thread, 2000) != WAIT_OBJECT_0) {
            error_report("winq-vk: window thread did not exit promptly");
        }
        CloseHandle(s->thread);
        s->thread = NULL;
        s->hwnd = NULL;
    }
}

bool win_vk_enabled(QemuConsole *con)
{
    return primary && primary->con == con;
}

void win_vk_set_cleanup(QemuConsole *con, void (*cleanup)(void *), void *opaque)
{
    if (win_vk_enabled(con)) {
        primary->cleanup = cleanup;
        primary->opaque = opaque;
    }
}

void win_vk_detach(WinVk *s)
{
    if (s && s == primary) {
        s->blob = false;
        s->dirty = true;
    } else if (s && s->window) {
        wv_drop_window(s);
    }
}

static bool wv_window(WinVk *s)
{
    WinVkWindow *w = g_new0(WinVkWindow, 1);

    w->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!w->ready) {
        g_free(w);
        return false;
    }
    w->refs = 2; /* one for QEMU, one for wv_pump */
    InitializeSRWLock(&w->cursor_lock);
    w->native = s == primary;
    w->resize = s->resize;
    w->seamless = s->seamless;
    w->auto_recapture = s->auto_recapture;
    w->con = s->con;
    w->kbd = qkbd_state_init(w->con);
    event_notifier_init(&w->notify, 0);
    event_notifier_set_handler(&w->notify, wv_drain);
    s->window = w;
    s->thread = CreateThread(NULL, 0, wv_pump, w, 0, NULL);
    if (!s->thread) {
        wv_unref_window(w);
        return false;
    }
    WaitForSingleObject(w->ready, 5000);
    if (!InterlockedExchange(&w->complete, 1)) {
        return false;
    }
    s->hwnd = w->hwnd;
    if (!s->hwnd) {
        return false;
    }
    /* Deliver releases after qdev has resumed the input devices. */
    w->vmstate = qemu_add_vm_change_state_handler_prio(wv_vm_state, w, INT_MAX);
    w->mouse_mode.notify = wv_mouse_mode;
    qemu_add_mouse_mode_change_notifier(&w->mouse_mode);
    wv_vm_state(w, runstate_is_running(), runstate_get());
    return true;
}

static bool wv_surface(WinVk *s)
{
    VkBool32 present;
    VkSurfaceFormatKHR formats[32];
    uint32_t n = ARRAY_SIZE(formats);
    VkFormatProperties features;

    if (!s->hwnd && !wv_window(s)) {
        return false;
    }
    WV_CHECK(s->CreateWin32SurfaceKHR(s->instance,
        &(VkWin32SurfaceCreateInfoKHR) {
            WV_TYPE(WIN32_SURFACE_CREATE_INFO_KHR), .hwnd = s->hwnd,
            .hinstance = GetModuleHandleW(NULL),
        }, NULL, &s->surface));
    WV_CHECK(s->GetPhysicalDeviceSurfaceSupportKHR(s->gpu, s->family,
                                                  s->surface, &present));
    if (!present) {
        return false;
    }
    s->GetPhysicalDeviceFormatProperties(s->gpu, VK_FORMAT_B8G8R8A8_UNORM,
                                         &features);
    if (!(features.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        return false;
    }
    WV_CHECK(s->GetPhysicalDeviceSurfaceFormatsKHR(s->gpu, s->surface,
                                                  &n, formats));
    for (unsigned i = 0; i < n; i++) {
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            return true;
        }
    }
    return false;
}

static bool wv_swap(WinVk *s)
{
    VkSurfaceCapabilitiesKHR caps;
    uint32_t n = 0;

    if (s != primary && s->hwnd && !IsWindowVisible(s->hwnd)) {
        wv_drop_window(s);
    }
    if (!s->surface && !wv_surface(s)) {
        if (s != primary) {
            wv_drop_window(s);
        }
        return false;
    }
    WV_CHECK(s->GetPhysicalDeviceSurfaceCapabilitiesKHR(s->gpu, s->surface,
                                                       &caps));
    if (!caps.currentExtent.width || !caps.currentExtent.height ||
        IsIconic(s->hwnd)) {
        wv_drop_swap(s);
        return true;
    }
    if (s->swap && caps.currentExtent.width == s->extent.width &&
        caps.currentExtent.height == s->extent.height) {
        return true;
    }
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        return false;
    }
    wv_drop_swap(s);
    s->extent = caps.currentExtent;
    WV_CHECK(s->CreateSwapchainKHR(s->dev, &(VkSwapchainCreateInfoKHR) {
        WV_TYPE(SWAPCHAIN_CREATE_INFO_KHR), .surface = s->surface,
        .minImageCount = caps.minImageCount, .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        .imageExtent = s->extent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE,
    }, NULL, &s->swap));
    WV_CHECK(s->GetSwapchainImagesKHR(s->dev, s->swap, &n, NULL));
    s->images = g_new(VkImage, n);
    WV_CHECK(s->GetSwapchainImagesKHR(s->dev, s->swap, &n, s->images));
    /* Only reuse a present semaphore after reacquiring its image. */
    s->rendered = g_new(VkSemaphore, n);
    for (; s->semaphores < n; s->semaphores++) {
        WV_CHECK(s->CreateSemaphore(s->dev, &(VkSemaphoreCreateInfo) {
            WV_TYPE(SEMAPHORE_CREATE_INFO),
        }, NULL, &s->rendered[s->semaphores]));
    }
    qemu_log_mask(LOG_GUEST_ERROR, "winq-vk: HWND=%p swap=%ux%u images=%u\n",
                  s->hwnd, s->extent.width, s->extent.height, n);
    return true;
}

static bool wv_init(WinVk *s, uint8_t uuid[16], uint8_t driver[16])
{
    VkPhysicalDevice devices[16];
    VkQueueFamilyProperties families[32];
    VkPhysicalDeviceIDProperties id = { WV_TYPE(PHYSICAL_DEVICE_ID_PROPERTIES) };
    VkPhysicalDeviceProperties2 props = {
        WV_TYPE(PHYSICAL_DEVICE_PROPERTIES_2), .pNext = &id,
    };
    uint32_t n = ARRAY_SIZE(devices);
    VkExternalBufferProperties ext = { WV_TYPE(EXTERNAL_BUFFER_PROPERTIES) };
    const char *instance_exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
    };
    const char *device_exts[] = {
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
    };
    VkExternalMemoryFeatureFlags features;

    s->dll = LoadLibraryExW(L"vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!s->dll) {
        return false;
    }
#define WV_LOAD(fn) \
    s->fn = (PFN_vk##fn)(void *)GetProcAddress(s->dll, "vk" #fn); \
    if (!s->fn) { \
        error_report("winq-vk: loader missing vk" #fn); \
        return false; \
    }
    WV_FUNCS(WV_LOAD)
#undef WV_LOAD
    WV_CHECK(s->CreateInstance(&(VkInstanceCreateInfo) {
        WV_TYPE(INSTANCE_CREATE_INFO), .pApplicationInfo = &(VkApplicationInfo) {
            WV_TYPE(APPLICATION_INFO), .apiVersion = VK_API_VERSION_1_1,
        }, .enabledExtensionCount = ARRAY_SIZE(instance_exts),
        .ppEnabledExtensionNames = instance_exts,
    }, NULL, &s->instance));
    WV_CHECK(s->EnumeratePhysicalDevices(s->instance, &n, devices));
    for (unsigned i = 0; i < n; i++) {
        s->GetPhysicalDeviceProperties2(devices[i], &props);
        if ((!uuid || !memcmp(uuid, id.deviceUUID, 16)) &&
            (!driver || !memcmp(driver, id.driverUUID, 16)) &&
            props.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            s->gpu = devices[i];
            memcpy(s->uuid, id.deviceUUID, 16);
            memcpy(s->driver, id.driverUUID, 16);
            break;
        }
    }
    if (!s->gpu || props.properties.apiVersion < VK_API_VERSION_1_1) {
        error_report("winq-vk: no matching Vulkan 1.1 device/driver UUID");
        return false;
    }
    s->GetPhysicalDeviceExternalBufferProperties(s->gpu,
        &(VkPhysicalDeviceExternalBufferInfo) {
            WV_TYPE(PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO),
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .handleType = WV_HANDLE,
        }, &ext);
    features = ext.externalMemoryProperties.externalMemoryFeatures;
    if (!(features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ||
        (features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)) {
        return false;
    }
    n = ARRAY_SIZE(families);
    s->GetPhysicalDeviceQueueFamilyProperties(s->gpu, &n, families);
    for (s->family = 0; s->family < n; s->family++) {
        if (families[s->family].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            break;
        }
    }
    if (s->family == n) {
        return false;
    }
    WV_CHECK(s->CreateDevice(s->gpu, &(VkDeviceCreateInfo) {
        WV_TYPE(DEVICE_CREATE_INFO), .enabledExtensionCount = ARRAY_SIZE(device_exts),
        .ppEnabledExtensionNames = device_exts, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &(VkDeviceQueueCreateInfo) {
            WV_TYPE(DEVICE_QUEUE_CREATE_INFO), .queueFamilyIndex = s->family,
            .queueCount = 1, .pQueuePriorities = &(float) { 1 },
        },
    }, NULL, &s->dev));
    s->GetDeviceQueue(s->dev, s->family, 0, &s->queue);
    WV_CHECK(s->CreateCommandPool(s->dev, &(VkCommandPoolCreateInfo) {
        WV_TYPE(COMMAND_POOL_CREATE_INFO), .queueFamilyIndex = s->family,
    }, NULL, &s->pool));
    WV_CHECK(s->AllocateCommandBuffers(s->dev, &(VkCommandBufferAllocateInfo) {
        WV_TYPE(COMMAND_BUFFER_ALLOCATE_INFO), .commandPool = s->pool,
        .commandBufferCount = 1,
    }, &s->cmd));
    WV_CHECK(s->CreateFence(s->dev, &(VkFenceCreateInfo) {
        WV_TYPE(FENCE_CREATE_INFO),
    }, NULL, &s->acquired));
    WV_CHECK(s->CreateFence(s->dev, &(VkFenceCreateInfo) {
        WV_TYPE(FENCE_CREATE_INFO),
    }, NULL, &s->submitted));
    qemu_log_mask(LOG_GUEST_ERROR, "winq-vk: adapter=%s queue=%u features=%x\n",
                  props.properties.deviceName, s->family, features);
    return true;
}

static void wv_drop_staging(WinVk *s)
{
    s->DestroyImage(s->dev, s->staging, NULL);
    s->FreeMemory(s->dev, s->memory, NULL);
    s->staging = NULL;
    s->memory = NULL;
    s->width = s->height = 0;
}

static void wv_drop_gl(WinVk *s);

static void wv_destroy(WinVk *s)
{
    if (s->root) {
        wglMakeCurrent(s->dc, s->root);
        wv_drop_gl(s);
        wglMakeCurrent(NULL, NULL);
        wglDeleteContext(s->root);
    }
    if (s->dc) {
        ReleaseDC(s->hwnd, s->dc);
    }
    wv_drop_window(s);
    if (s->dev) {
        if (s->mapped) {
            s->UnmapMemory(s->dev, s->upload.vk_memory);
        }
        s->DestroyBuffer(s->dev, s->upload.vk_buffer, NULL);
        s->FreeMemory(s->dev, s->upload.vk_memory, NULL);
        s->DestroyFence(s->dev, s->submitted, NULL);
        wv_drop_staging(s);
        s->DestroyFence(s->dev, s->acquired, NULL);
        s->DestroyCommandPool(s->dev, s->pool, NULL);
        s->DestroyDevice(s->dev, NULL);
    }
    if (s->instance) {
        s->DestroyInstance(s->instance, NULL);
    }
    if (s->dll) {
        FreeLibrary(s->dll);
    }
    g_free(s);
}

void win_vk_release(WinVk **owner, WinVkBuffer **buffer)
{
    WinVk *s = *owner;
    WinVkBuffer *res = *buffer;

    if (res) {
        s->DestroyBuffer(s->dev, res->vk_buffer, NULL);
        s->FreeMemory(s->dev, res->vk_memory, NULL);
        QLIST_REMOVE(res, next);
        trace_win32_vk_buffer("release", res, s->refs - 1);
        g_clear_pointer(buffer, g_free);
        if (!--s->refs) {
            if (s != primary) {
                wv_destroy(s);
            }
            *owner = NULL;
        }
    }
}

static bool wv_bind(WinVk *s, WinVkBuffer *res,
                    HANDLE handle, uint64_t size, uint32_t type)
{
    VkMemoryDedicatedRequirements dedicated = {
        WV_TYPE(MEMORY_DEDICATED_REQUIREMENTS),
    };
    VkMemoryRequirements2 req = {
        WV_TYPE(MEMORY_REQUIREMENTS_2), .pNext = &dedicated,
    };

    if (!size || type >= VK_MAX_MEMORY_TYPES) {
        return false;
    }
    WV_CHECK(s->CreateBuffer(s->dev, &(VkBufferCreateInfo) {
        WV_TYPE(BUFFER_CREATE_INFO), .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .size = size, .pNext = &(VkExternalMemoryBufferCreateInfo) {
            WV_TYPE(EXTERNAL_MEMORY_BUFFER_CREATE_INFO), .handleTypes = WV_HANDLE,
        },
    }, NULL, &res->vk_buffer));
    s->GetBufferMemoryRequirements2(s->dev, &(VkBufferMemoryRequirementsInfo2) {
        WV_TYPE(BUFFER_MEMORY_REQUIREMENTS_INFO_2), .buffer = res->vk_buffer,
    }, &req);
    if (dedicated.requiresDedicatedAllocation || req.memoryRequirements.size > size ||
        !(req.memoryRequirements.memoryTypeBits & (1u << type))) {
        error_report("winq-vk: incompatible buffer size=%" PRIu64
                     " memoryTypeBits=%#x dedicated=%d",
                     req.memoryRequirements.size, req.memoryRequirements.memoryTypeBits,
                     dedicated.requiresDedicatedAllocation);
        return false;
    }
    WV_CHECK(s->AllocateMemory(s->dev, &(VkMemoryAllocateInfo) {
        WV_TYPE(MEMORY_ALLOCATE_INFO), .allocationSize = size, .memoryTypeIndex = type,
        .pNext = &(VkImportMemoryWin32HandleInfoKHR) {
            WV_TYPE(IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR),
            .handleType = WV_HANDLE, .handle = handle,
        },
    }, NULL, &res->vk_memory));
    WV_CHECK(s->BindBufferMemory(s->dev, res->vk_buffer, res->vk_memory, 0));
    return true;
}

static VkFormat wv_format(pixman_format_code_t format)
{
    switch (format) {
    case PIXMAN_a8r8g8b8:
    case PIXMAN_x8r8g8b8:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case PIXMAN_a8b8g8r8:
    case PIXMAN_x8b8g8r8:
        return VK_FORMAT_R8G8B8A8_UNORM;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

bool win_vk_select(WinVk *s, pixman_format_code_t format)
{
    if (!wv_format(format) || s->failed) {
        return false;
    }
    if (s == primary && s->tex) {
        qemu_console_gl_scanout_disable(s->con);
    }
    return true;
}

bool win_vk_failed(QemuConsole *con)
{
    return win_vk_enabled(con) && primary->failed;
}

bool win_vk_import(WinVk **owner, QemuConsole *con, WinVkBuffer **buffer,
                   HANDLE handle, uint8_t uuid[16], uint8_t driver[16],
                   uint64_t size, uint32_t type)
{
    WinVk *s = *owner;
    WinVkBuffer *res;

    if (!s && win_vk_enabled(con)) {
        s = primary;
    }
    if (!s) {
        s = g_new0(WinVk, 1);
        s->con = con;
        if (!wv_init(s, uuid, driver)) {
            wv_destroy(s);
            return false;
        }
    }
    if (memcmp(uuid, s->uuid, 16) || memcmp(driver, s->driver, 16)) {
        error_report("winq-vk: incompatible scanout device or driver");
        return false;
    }
    res = g_new0(WinVkBuffer, 1);
    res->allocation = size;
    s->refs++;
    res->owner = owner;
    res->slot = buffer;
    QLIST_INSERT_HEAD(&s->imports, res, next);
    trace_win32_vk_buffer("retain", res, s->refs);
    *owner = s;
    *buffer = res;
    if (!wv_bind(s, res, handle, size, type)) {
        win_vk_release(owner, buffer);
        return false;
    }
    return true;
}

static bool wv_staging(WinVk *s, VkFormat format, uint32_t width, uint32_t height)
{
    VkFormatProperties features;
    VkPhysicalDeviceMemoryProperties mem;
    VkMemoryRequirements req;
    unsigned type;

    if (s->format == format && s->width == width && s->height == height) {
        return true;
    }
    wv_drop_staging(s);
    s->GetPhysicalDeviceFormatProperties(s->gpu, format, &features);
    if (!(features.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        return false;
    }
    WV_CHECK(s->CreateImage(s->dev, &(VkImageCreateInfo) {
        WV_TYPE(IMAGE_CREATE_INFO), .imageType = VK_IMAGE_TYPE_2D,
        .format = format, .extent = { width, height, 1 },
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
    }, NULL, &s->staging));
    s->GetImageMemoryRequirements(s->dev, s->staging, &req);
    s->GetPhysicalDeviceMemoryProperties(s->gpu, &mem);
    for (type = 0; type < mem.memoryTypeCount; type++) {
        if ((req.memoryTypeBits & (1u << type)) &&
            (mem.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            break;
        }
    }
    if (type == mem.memoryTypeCount) {
        return false;
    }
    WV_CHECK(s->AllocateMemory(s->dev, &(VkMemoryAllocateInfo) {
        WV_TYPE(MEMORY_ALLOCATE_INFO), .allocationSize = req.size,
        .memoryTypeIndex = type, .pNext = &(VkMemoryDedicatedAllocateInfo) {
            WV_TYPE(MEMORY_DEDICATED_ALLOCATE_INFO), .image = s->staging,
        },
    }, NULL, &s->memory));
    WV_CHECK(s->BindImageMemory(s->dev, s->staging, s->memory, 0));
    s->format = format;
    s->width = width;
    s->height = height;
    return true;
}

static void wv_barrier(WinVk *s, VkImage image, VkImageLayout from,
                       VkImageLayout to, unsigned src, unsigned dst)
{
    VkImageMemoryBarrier b = {
        WV_TYPE(IMAGE_MEMORY_BARRIER), .image = image,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        .oldLayout = from, .newLayout = to, .srcAccessMask = src, .dstAccessMask = dst,
    };

    s->CmdPipelineBarrier(s->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                          0, NULL, 0, NULL, 1, &b);
}

static bool wv_blit_gl(WinVk *s);
static void wv_gl_barrier(WinVk *s, bool acquire);

/*
 * A resize may race acquisition. Keep the next redraw pending and let a
 * producer finish its transfer even when there is no drawable this frame.
 */
static bool wv_acquire(WinVk *s, uint32_t *index, VkImage *dst)
{
    VkResult status;

    if (!wv_swap(s)) {
        return false;
    }
    if (!s->swap) {
        return true;
    }
    WV_CHECK(s->ResetFences(s->dev, 1, &s->acquired));
    status = s->AcquireNextImageKHR(s->dev, s->swap, 1000000000ULL,
                                    NULL, s->acquired, index);
    if (status == VK_ERROR_OUT_OF_DATE_KHR || status == VK_TIMEOUT) {
        if (status == VK_ERROR_OUT_OF_DATE_KHR) {
            wv_drop_swap(s);
        }
        InterlockedExchange(&s->window->redraw, 1);
        return true;
    }
    if (status != VK_SUBOPTIMAL_KHR) {
        WV_CHECK(status);
    }
    s->suboptimal = status == VK_SUBOPTIMAL_KHR;
    WV_CHECK(s->WaitForFences(s->dev, 1, &s->acquired, VK_TRUE, UINT64_MAX));
    *dst = s->images[*index];
    return true;
}

/* Publish the visible blit source, including a cached blob on restore.
 * A disabled output's placeholder is not a guest mode change. */
static void wv_publish_guest_size(WinVk *s, SIZE guest)
{
    uint64_t size = wv_pack_size(guest.cx, guest.cy);

    if (guest.cx <= 0 || guest.cy <= 0 ||
        size == qatomic_read(&s->window->guest_size) ||
        (!s->tex && !s->blob && surface_is_placeholder(s->fb))) {
        return;
    }
    qatomic_set(&s->window->guest_size, size);
    qemu_log_mask(LOG_GUEST_ERROR, "winq-vk: %s scanout=%ldx%ld\n",
                  s->blob ? "blob" : s->tex ? "gl" : "surface",
                  guest.cx, guest.cy);
    PostMessageW(s->hwnd, WM_APP + 2, 0, 0);
}

static bool wv_frame(WinVk *s, VkBuffer buffer,
                     const WinVkFrame *out)
{
    VkBufferMemoryBarrier owner = {
        WV_TYPE(BUFFER_MEMORY_BARRIER), .buffer = buffer, .size = VK_WHOLE_SIZE,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
        .dstQueueFamilyIndex = s->family,
    };
    VkImageSubresourceLayers layer = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    uint32_t i = 0;
    VkResult status = VK_SUCCESS;
    VkImage dst = NULL;
    SIZE guest = { 0 };
    bool gl = !buffer && out;
    bool blob = buffer && buffer != s->upload.vk_buffer;
    int64_t start = g_get_monotonic_time(), submit, present, wait, end;

    if (!wv_acquire(s, &i, &dst)) {
        return false;
    }
    if (!dst && !blob) {
        return true;
    }
    if (buffer && !wv_staging(s, wv_format(out->format),
                              out->width, out->height)) {
        return false;
    }
    WV_CHECK(s->ResetCommandPool(s->dev, s->pool, 0));
    WV_CHECK(s->BeginCommandBuffer(s->cmd, &(VkCommandBufferBeginInfo) {
        WV_TYPE(COMMAND_BUFFER_BEGIN_INFO),
    }));
    if (gl) {
        if (!wv_blit_gl(s)) {
            return false;
        }
    } else if (buffer) {
        if (blob) {
            s->CmdPipelineBarrier(s->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                  0, NULL, 1, &owner, 0, NULL);
        }
        wv_barrier(s, s->staging, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        s->CmdCopyBufferToImage(s->cmd, buffer, s->staging,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
            &(VkBufferImageCopy) {
                .bufferOffset = out->offset, .bufferRowLength = out->stride / 4,
                .imageSubresource = layer, .imageExtent = { s->width, s->height, 1 },
            });
        if (blob) {
            owner.srcQueueFamilyIndex = s->family;
            owner.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            owner.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            owner.dstAccessMask = 0;
            s->CmdPipelineBarrier(s->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                                  0, NULL, 1, &owner, 0, NULL);
        }
        wv_barrier(s, s->staging, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_TRANSFER_READ_BIT);
    }
    if (dst) {
        RECT view;

        guest = (SIZE){ gl ? out->width : s->width,
                        gl ? out->height : s->height };
        view = wv_image_rect(guest, s->extent.width, s->extent.height);
        wv_barrier(s, dst, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                   VK_ACCESS_TRANSFER_WRITE_BIT);
        if (view.right != s->extent.width || view.bottom != s->extent.height) {
            s->CmdClearColorImage(s->cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                &(VkClearColorValue){ .float32 = { 0, 0, 0, 1 } }, 1,
                &(VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });
            wv_barrier(s, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        }
        s->CmdBlitImage(s->cmd, gl ? s->shared : s->staging,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
            &(VkImageBlit) {
                .srcSubresource = layer, .dstSubresource = layer,
                .srcOffsets[1] = { guest.cx, guest.cy, 1 },
                .dstOffsets[0] = { view.left, view.top, 0 },
                .dstOffsets[1] = { view.right, view.bottom, 1 },
            }, VK_FILTER_NEAREST);
        wv_barrier(s, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    }
    if (gl) {
        wv_gl_barrier(s, false);
    }
    WV_CHECK(s->EndCommandBuffer(s->cmd));
    WV_CHECK(s->ResetFences(s->dev, 1, &s->submitted));
    submit = g_get_monotonic_time();
    WV_CHECK(s->QueueSubmit(s->queue, 1, &(VkSubmitInfo) {
        WV_TYPE(SUBMIT_INFO), .commandBufferCount = 1, .pCommandBuffers = &s->cmd,
        .waitSemaphoreCount = gl ? 1 : 0, .pWaitSemaphores = &s->ready,
        .pWaitDstStageMask = &(VkPipelineStageFlags){ VK_PIPELINE_STAGE_TRANSFER_BIT },
        .signalSemaphoreCount = dst ? (gl ? 2 : 1) : 0,
        .pSignalSemaphores = dst ? (VkSemaphore[]){ s->rendered[i], s->done }
                                 : NULL,
    }, s->submitted));
    present = g_get_monotonic_time();
    if (dst) {
        status = s->QueuePresentKHR(s->queue, &(VkPresentInfoKHR) {
            WV_TYPE(PRESENT_INFO_KHR), .swapchainCount = 1,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &s->rendered[i],
            .pSwapchains = &s->swap, .pImageIndices = &i,
        });
    }
    wait = g_get_monotonic_time();
    /* Complete the buffer read before acknowledging FLUSH, even on resize. */
    WV_CHECK(s->WaitForFences(s->dev, 1, &s->submitted, VK_TRUE, UINT64_MAX));
    end = g_get_monotonic_time();
    trace_win32_vk_frame(!dst ? "cache" : !out ? "redraw" : gl ? "gl" :
                         blob ? "blob" : "surface", end, submit - start,
                         present - submit, wait - present, end - wait, status);
    if (dst && (status == VK_SUCCESS || status == VK_SUBOPTIMAL_KHR)) {
        wv_publish_guest_size(s, guest);
    }
    if (status == VK_ERROR_OUT_OF_DATE_KHR || status == VK_SUBOPTIMAL_KHR ||
        (dst && status == VK_SUCCESS && s->suboptimal)) {
        wv_drop_swap(s);
        InterlockedExchange(&s->window->redraw, 1);
    } else {
        WV_CHECK(status);
    }
    return true;
}

bool win_vk_present(WinVk *s, WinVkBuffer *buffer, const WinVkFrame *frame)
{
    uint64_t end = frame->offset + (uint64_t)frame->stride * (frame->height - 1)
                   + frame->width * 4ULL;

    if (!wv_format(frame->format) || end > buffer->allocation || s->failed) {
        return false;
    }
    s->blob = true;
    s->failed = !wv_frame(s, buffer->vk_buffer, frame);
    return !s->failed;
}

/* Host-visible memory is reserved for QEMU's software DisplaySurface. */
static bool wv_upload(WinVk *s)
{
    WinVkBuffer *b = &s->upload;
    WinVkFrame f = { .format = PIXMAN_x8r8g8b8,
                     .width = surface_width(s->fb),
                     .height = surface_height(s->fb) };
    VkMemoryRequirements2 req = { WV_TYPE(MEMORY_REQUIREMENTS_2) };
    VkPhysicalDeviceMemoryProperties mem;
    unsigned flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint64_t size = (uint64_t)f.width * f.height * 4;
    pixman_image_t *dst;

    if (!size) {
        return true;
    }
    f.stride = f.width * 4;
    if (b->allocation < size) {
        unsigned type;

        if (s->mapped) {
            s->UnmapMemory(s->dev, b->vk_memory);
            s->mapped = NULL;
        }
        s->DestroyBuffer(s->dev, b->vk_buffer, NULL);
        s->FreeMemory(s->dev, b->vk_memory, NULL);
        *b = (WinVkBuffer){ 0 };
        WV_CHECK(s->CreateBuffer(s->dev, &(VkBufferCreateInfo) {
            WV_TYPE(BUFFER_CREATE_INFO), .size = size,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        }, NULL, &b->vk_buffer));
        s->GetBufferMemoryRequirements2(s->dev, &(VkBufferMemoryRequirementsInfo2) {
            WV_TYPE(BUFFER_MEMORY_REQUIREMENTS_INFO_2), .buffer = b->vk_buffer,
        }, &req);
        s->GetPhysicalDeviceMemoryProperties(s->gpu, &mem);
        for (type = 0; type < mem.memoryTypeCount; type++) {
            if ((req.memoryRequirements.memoryTypeBits & (1u << type)) &&
                (mem.memoryTypes[type].propertyFlags & flags) == flags) {
                break;
            }
        }
        if (type == mem.memoryTypeCount) {
            return false;
        }
        WV_CHECK(s->AllocateMemory(s->dev, &(VkMemoryAllocateInfo) {
            WV_TYPE(MEMORY_ALLOCATE_INFO), .memoryTypeIndex = type,
            .allocationSize = req.memoryRequirements.size,
        }, NULL, &b->vk_memory));
        WV_CHECK(s->BindBufferMemory(s->dev, b->vk_buffer, b->vk_memory, 0));
        WV_CHECK(s->MapMemory(s->dev, b->vk_memory, 0, size, 0, &s->mapped));
        b->allocation = size;
    }
    dst = pixman_image_create_bits(f.format, f.width, f.height, s->mapped, f.stride);
    if (!dst) {
        return false;
    }
    pixman_image_composite32(PIXMAN_OP_SRC, s->fb->image, NULL, dst,
                             0, 0, 0, 0, 0, 0, f.width, f.height);
    pixman_image_unref(dst);
    return wv_frame(s, b->vk_buffer, &f);
}

static void wv_drop_gl(WinVk *s)
{
    if (s->read_fb) {
        glDeleteFramebuffers(1, &s->read_fb);
        glDeleteFramebuffers(1, &s->draw_fb);
        glDeleteTextures(1, &s->shared_tex);
        glDeleteMemoryObjectsEXT(1, &s->gl_memory);
        s->read_fb = s->draw_fb = s->shared_tex = s->gl_memory = 0;
    }
    if (s->gl_ready) {
        glDeleteSemaphoresEXT(1, &s->gl_ready);
        s->gl_ready = 0;
    }
    if (s->gl_done) {
        glDeleteSemaphoresEXT(1, &s->gl_done);
        s->gl_done = 0;
    }
    if (s->dev) {
        s->DestroySemaphore(s->dev, s->ready, NULL);
        s->DestroySemaphore(s->dev, s->done, NULL);
        s->DestroyImage(s->dev, s->shared, NULL);
        s->FreeMemory(s->dev, s->shared_mem, NULL);
    }
    s->ready = s->done = NULL;
    s->shared = NULL;
    if (s->external) {
        CloseHandle(s->external);
        s->external = NULL;
    }
    s->shared_mem = NULL;
    s->pending = false;
}

static bool wv_export_sem(WinVk *s, VkSemaphore *sem, GLuint *name)
{
    HANDLE handle;
    PFN_vkGetSemaphoreWin32HandleKHR get = (PFN_vkGetSemaphoreWin32HandleKHR)
        s->GetDeviceProcAddr(s->dev, "vkGetSemaphoreWin32HandleKHR");

    if (!get) {
        return false;
    }
    WV_CHECK(s->CreateSemaphore(s->dev, &(VkSemaphoreCreateInfo) {
        WV_TYPE(SEMAPHORE_CREATE_INFO),
        .pNext = &(VkExportSemaphoreCreateInfo) {
            WV_TYPE(EXPORT_SEMAPHORE_CREATE_INFO),
            .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
        },
    }, NULL, sem));
    WV_CHECK(get(s->dev, &(VkSemaphoreGetWin32HandleInfoKHR) {
        WV_TYPE(SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR), .semaphore = *sem,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
    }, &handle));
    glGenSemaphoresEXT(1, name);
    glImportSemaphoreWin32HandleEXT(*name, GL_HANDLE_TYPE_OPAQUE_WIN32_EXT, handle);
    CloseHandle(handle);
    return glGetError() == GL_NO_ERROR;
}

static bool wv_shared_image(WinVk *s)
{
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties mem;
    unsigned type;
    HANDLE handle;
    GLint dedicated = GL_TRUE;
    PFN_vkGetMemoryWin32HandleKHR get = (PFN_vkGetMemoryWin32HandleKHR)
        s->GetDeviceProcAddr(s->dev, "vkGetMemoryWin32HandleKHR");

    if (!get || !epoxy_has_gl_extension("GL_EXT_memory_object_win32") ||
        !epoxy_has_gl_extension("GL_EXT_semaphore_win32")) {
        error_report("winq-vk: WGL external memory and semaphores required");
        return false;
    }
    wv_drop_gl(s);
    WV_CHECK(s->CreateImage(s->dev, &(VkImageCreateInfo) {
        WV_TYPE(IMAGE_CREATE_INFO), .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { s->w, s->h, 1 },
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .pNext = &(VkExternalMemoryImageCreateInfo) {
            WV_TYPE(EXTERNAL_MEMORY_IMAGE_CREATE_INFO), .handleTypes = WV_HANDLE,
        },
    }, NULL, &s->shared));
    s->GetImageMemoryRequirements(s->dev, s->shared, &req);
    s->GetPhysicalDeviceMemoryProperties(s->gpu, &mem);
    for (type = 0; type < mem.memoryTypeCount; type++) {
        if ((req.memoryTypeBits & (1u << type)) &&
            (mem.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            break;
        }
    }
    if (type == mem.memoryTypeCount) {
        return false;
    }
    WV_CHECK(s->AllocateMemory(s->dev, &(VkMemoryAllocateInfo) {
        WV_TYPE(MEMORY_ALLOCATE_INFO), .allocationSize = req.size,
        .memoryTypeIndex = type, .pNext = &(VkMemoryDedicatedAllocateInfo) {
            WV_TYPE(MEMORY_DEDICATED_ALLOCATE_INFO), .image = s->shared,
            .pNext = &(VkExportMemoryAllocateInfo) {
                WV_TYPE(EXPORT_MEMORY_ALLOCATE_INFO), .handleTypes = WV_HANDLE,
            },
        },
    }, NULL, &s->shared_mem));
    WV_CHECK(s->BindImageMemory(s->dev, s->shared, s->shared_mem, 0));
    WV_CHECK(get(s->dev, &(VkMemoryGetWin32HandleInfoKHR) {
        WV_TYPE(MEMORY_GET_WIN32_HANDLE_INFO_KHR), .memory = s->shared_mem,
        .handleType = WV_HANDLE,
    }, &handle));
    glGenFramebuffers(1, &s->read_fb);
    glGenFramebuffers(1, &s->draw_fb);
    glCreateMemoryObjectsEXT(1, &s->gl_memory);
    glMemoryObjectParameterivEXT(s->gl_memory, GL_DEDICATED_MEMORY_OBJECT_EXT,
                                 &dedicated);
    glImportMemoryWin32HandleEXT(s->gl_memory, req.size,
                                 GL_HANDLE_TYPE_OPAQUE_WIN32_EXT, handle);
    /* The WGL driver may defer opening the NT allocation until storage
     * creation. Retain it until the importing GL memory object is gone. */
    s->external = handle;
    glGenTextures(1, &s->shared_tex);
    glBindTexture(GL_TEXTURE_2D, s->shared_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_OPTIMAL_TILING_EXT);
    glTexStorageMem2DEXT(GL_TEXTURE_2D, 1, GL_RGBA8, s->w, s->h, s->gl_memory, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s->draw_fb);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, s->shared_tex, 0);
    if (glGetError() || glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) !=
        GL_FRAMEBUFFER_COMPLETE || !wv_export_sem(s, &s->ready, &s->gl_ready) ||
        !wv_export_sem(s, &s->done, &s->gl_done)) {
        return false;
    }
    s->shared_w = s->w;
    s->shared_h = s->h;
    qemu_log_mask(LOG_GUEST_ERROR, "winq-vk: shared GL image %ux%u\n", s->w, s->h);
    return true;
}

static void wv_gl_barrier(WinVk *s, bool acquire)
{
    VkImageMemoryBarrier barrier = {
        WV_TYPE(IMAGE_MEMORY_BARRIER), .image = s->shared,
        .srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_EXTERNAL : s->family,
        .dstQueueFamilyIndex = acquire ? s->family : VK_QUEUE_FAMILY_EXTERNAL,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        .oldLayout = acquire ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .newLayout = acquire ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
        .srcAccessMask = acquire ? 0 : VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = acquire ? VK_ACCESS_TRANSFER_READ_BIT : 0,
    };

    s->CmdPipelineBarrier(s->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                          0, NULL, 0, NULL, 1, &barrier);
}

static bool wv_blit_gl(WinVk *s)
{
    GLenum layout = GL_LAYOUT_GENERAL_EXT;

    if ((!s->shared || s->shared_w != s->w || s->shared_h != s->h) &&
        !wv_shared_image(s)) {
        return false;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s->read_fb);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, s->tex, 0);
    if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        return false;
    }
    if (s->pending) {
        glWaitSemaphoreEXT(s->gl_done, 0, NULL, 1, &s->shared_tex, &layout);
    }
    glBlitFramebuffer(s->x, s->y, s->x + s->w, s->y + s->h,
                      0, s->top ? s->h : 0, s->w, s->top ? 0 : s->h,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, 0, 0);
    glSignalSemaphoreEXT(s->gl_ready, 0, NULL, 1, &s->shared_tex, &layout);
    glFlush();
    if (glGetError()) {
        return false;
    }
    wv_gl_barrier(s, true);
    s->pending = true;
    return true;
}

static QEMUGLContext wv_create(DisplayGLCtx *ctx, QEMUGLParams *p)
{
    WinVk *s = container_of(ctx, WinVk, dgc);
    int attr[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, p->major_ver,
                   WGL_CONTEXT_MINOR_VERSION_ARB, p->minor_ver,
                   WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0 };
    HGLRC prev = wglGetCurrentContext(), gl;
    HDC dc = wglGetCurrentDC();

    if (!wglMakeCurrent(s->dc, s->root)) {
        return NULL;
    }
    gl = wglCreateContextAttribsARB(s->dc, s->root, attr);
    wglMakeCurrent(dc, prev);
    trace_win32_vk_context("create", gl);
    return gl;
}

static void wv_delete(DisplayGLCtx *ctx, QEMUGLContext gl)
{
    if (gl == wglGetCurrentContext()) {
        wglMakeCurrent(NULL, NULL);
    }
    if (wglDeleteContext(gl)) {
        trace_win32_vk_context("delete", gl);
    } else {
        error_report("winq-vk: cannot delete WGL context %p", gl);
    }
}

static int wv_current(DisplayGLCtx *ctx, QEMUGLContext gl)
{
    WinVk *s = container_of(ctx, WinVk, dgc);
    HGLRC prev = wglGetCurrentContext();
    GLsync written = NULL;

    /*
     * Link the virgl producer to context zero and the scanout reader. The
     * imported Vulkan semaphores only protect the intermediate GL image.
     */
    if (prev && gl && prev != gl && prev != s->root &&
        wglGetCurrentDC() == s->dc) {
        written = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!written) {
            return -1;
        }
        glFlush();
    }
    if (!wglMakeCurrent(gl ? s->dc : NULL, gl)) {
        if (written && wglGetCurrentContext() == prev) {
            glDeleteSync(written);
        }
        return -1;
    }
    if (written) {
        glWaitSync(written, 0, GL_TIMEOUT_IGNORED);
        glDeleteSync(written);
    }
    return 0;
}

static bool wv_compatible(DisplayGLCtx *ctx, DisplayChangeListener *dcl)
{
    return dcl == &container_of(ctx, WinVk, dgc)->dcl;
}

static const DisplayGLCtxOps wv_ctx_ops = {
    .dpy_gl_ctx_is_compatible_dcl = wv_compatible,
    .dpy_gl_ctx_create = wv_create,
    .dpy_gl_ctx_destroy = wv_delete,
    .dpy_gl_ctx_make_current = wv_current,
};

static void wv_disable(DisplayChangeListener *dcl)
{
    WinVk *s = container_of(dcl, WinVk, dcl);

    s->tex = 0;
    s->blob = false;
    s->dirty = true;
}

static void wv_switch(DisplayChangeListener *dcl, DisplaySurface *fb)
{
    WinVk *s = container_of(dcl, WinVk, dcl);

    s->fb = fb;
    wv_disable(dcl);
}

static void wv_update(DisplayChangeListener *dcl, int x, int y, int w, int h)
{
    WinVk *s = container_of(dcl, WinVk, dcl);

    s->dirty = true;
}

static void wv_texture(DisplayChangeListener *dcl, uint32_t id, bool top,
                       uint32_t bw, uint32_t bh, uint32_t x, uint32_t y,
                       uint32_t w, uint32_t h, void *d3d)
{
    WinVk *s = container_of(dcl, WinVk, dcl);

    s->blob = false;
    s->tex = id;
    s->top = top;
    s->x = x;
    s->y = y;
    s->w = w;
    s->h = h;
}

static void wv_flush(DisplayChangeListener *dcl, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h)
{
    WinVk *s = container_of(dcl, WinVk, dcl);
    WinVkFrame frame = { .width = s->w, .height = s->h };
    HGLRC prev;
    HDC dc;

    if (!s->tex || s->blob || s->failed) {
        return;
    }
    prev = wglGetCurrentContext();
    dc = wglGetCurrentDC();
    if (wv_current(&s->dgc, s->root) || !wv_frame(s, NULL, &frame)) {
        error_report("winq-vk: GL texture %u presentation failed", s->tex);
        s->failed = true;
    }
    wglMakeCurrent(dc, prev);
}

static void wv_refresh(DisplayChangeListener *dcl)
{
    WinVk *s = container_of(dcl, WinVk, dcl);

    qemu_console_hw_update(dcl->con);
    if (s->failed) {
        return;
    }
    if (s->blob) {
        /*
         * FLUSH already returned the buffer to the producer. Repaint only
         * from our own transfer image, without touching the external slot.
         */
        if (InterlockedExchange(&s->window->redraw, 0)) {
            s->failed = !wv_frame(s, NULL, NULL);
        }
        return;
    }
    if (InterlockedExchange(&s->window->redraw, 0)) {
        s->dirty = true;
        if (s->tex) {
            wv_flush(dcl, 0, 0, s->w, s->h);
        }
    }
    /* A disabled GL scanout can leave the old fallback surface cached. */
    if (s->dirty && !s->tex && s->fb && s->fb == qemu_console_surface(s->con)) {
        s->dirty = false;
        if (!wv_upload(s)) {
            error_report("winq-vk: surface upload failed");
            s->failed = true;
        }
    }
}

static const DisplayChangeListenerOps wv_ops = {
    .dpy_name = "win32-vulkan",
    .dpy_refresh = wv_refresh,
    .dpy_gfx_update = wv_update,
    .dpy_gfx_switch = wv_switch,
    .dpy_mouse_set = wv_mouse_set,
    .dpy_cursor_define = wv_cursor_define,
    .dpy_gl_scanout_disable = wv_disable,
    .dpy_gl_scanout_texture = wv_texture,
    .dpy_gl_update = wv_flush,
};

static void wv_early(DisplayOptions *opts)
{
    display_opengl = !opts->has_gl || opts->gl != DISPLAY_GL_MODE_OFF;
}

static void wv_start(DisplayState *ds, DisplayOptions *opts)
{
    WinVk *s = primary = g_new0(WinVk, 1);
    uint8_t uuid[16], *match = NULL;

    wv_set_dpi();
    s->resize = opts->u.win32_vulkan.has_resize ?
                opts->u.win32_vulkan.resize : DISPLAY_WIN32_VULKAN_RESIZE_GUEST;
    s->seamless = !opts->u.win32_vulkan.has_seamless ||
                  opts->u.win32_vulkan.seamless;
    s->auto_recapture = !opts->u.win32_vulkan.has_auto_recapture ||
                        opts->u.win32_vulkan.auto_recapture;
    s->con = qemu_console_lookup_default();
    if (!s->con || !qemu_console_is_graphic(s->con) || !wv_window(s)) {
        error_report("winq-vk: a primary graphics console and HWND are required");
        exit(1);
    }
    if (display_opengl) {
        PIXELFORMATDESCRIPTOR p = {
            .nSize = sizeof(p), .nVersion = 1,
            .dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
            .iPixelType = PFD_TYPE_RGBA, .cColorBits = 32,
        };

        s->dc = GetDC(s->hwnd);
        if (!s->dc || !SetPixelFormat(s->dc, ChoosePixelFormat(s->dc, &p), &p) ||
            !(s->root = wglCreateContext(s->dc)) || !wglMakeCurrent(s->dc, s->root) ||
            !epoxy_has_wgl_extension(s->dc, "WGL_ARB_create_context")) {
            error_report("winq-vk: cannot initialize WGL");
            exit(1);
        }
        qemu_log_mask(LOG_GUEST_ERROR, "winq-vk: GL %s\n", glGetString(GL_RENDERER));
        if (epoxy_has_gl_extension("GL_EXT_memory_object")) {
            glGetUnsignedBytei_vEXT(GL_DEVICE_UUID_EXT, 0, uuid);
            if (!glGetError()) {
                match = uuid;
            }
        }
        s->dgc.ops = &wv_ctx_ops;
        qemu_console_set_display_gl_ctx(s->con, &s->dgc);
    }
    if (!wv_init(s, match, NULL) || !wv_surface(s)) {
        error_report("winq-vk: cannot initialize Vulkan WSI");
        exit(1);
    }
    qemu_console_register_listener(s->con, &s->dcl, &wv_ops);
    wv_apply_ui_size(s->window);
    qemu_console_set_window_id(s->con, (uintptr_t)s->hwnd);
    if (opts->full_screen) {
        PostMessageW(s->hwnd, WM_APP + 1, 0, 0);
    }
}

static void wv_cleanup(void)
{
    if (primary) {
        /*
         * QEMU can leave devices realized on process exit. Drain the producer
         * while its WGL share group and console callbacks are still alive.
         */
        if (primary->cleanup) {
            primary->cleanup(primary->opaque);
        }
        qemu_console_unregister_listener(&primary->dcl);
        qemu_console_set_window_id(primary->con, 0);
        if (primary->root) {
            qemu_console_set_display_gl_ctx(primary->con, NULL);
        }
        while (!QLIST_EMPTY(&primary->imports)) {
            WinVkBuffer *b = QLIST_FIRST(&primary->imports);
            win_vk_release(b->owner, b->slot);
        }
        wv_destroy(primary);
        primary = NULL;
    }
}

static QemuDisplay win32_vulkan = {
    .type = DISPLAY_TYPE_WIN32_VULKAN,
    .early_init = wv_early,
    .init = wv_start,
    .cleanup = wv_cleanup,
};

static void wv_register(void)
{
    qemu_display_register(&win32_vulkan);
}

type_init(wv_register);
