/*
 * Experimental Win32 Venus scanout for the primary display.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Only for linear, non-dedicated OPAQUE_WIN32 allocations. Venera must
 * finish producing pixels before FLUSH and fence reuse on its response.
 * The renderer export ABI does not supply a producer semaphore. This
 * synchronous path cannot substitute for one with asynchronous producers.
 * The command queue serializes all Vulkan calls. The UI thread only pumps
 * its HWND, including while WSI calls synchronously dispatch messages.
 */

#include "qemu/event_notifier.h"
#include "qemu/main-loop.h"
#include "ui/input.h"
#include "ui/kbd-state.h"

#define WV_FUNCS(F) \
    F(CreateInstance) F(DestroyInstance) F(EnumeratePhysicalDevices) \
    F(GetPhysicalDeviceProperties2) F(GetPhysicalDeviceMemoryProperties) \
    F(GetPhysicalDeviceQueueFamilyProperties) F(GetPhysicalDeviceFormatProperties) \
    F(GetPhysicalDeviceExternalBufferProperties) F(CreateDevice) F(DestroyDevice) \
    F(GetDeviceQueue) F(CreateBuffer) F(DestroyBuffer) F(GetBufferMemoryRequirements2) \
    F(AllocateMemory) F(FreeMemory) F(BindBufferMemory) F(CreateCommandPool) \
    F(DestroyCommandPool) F(AllocateCommandBuffers) F(ResetCommandPool) \
    F(BeginCommandBuffer) F(EndCommandBuffer) F(CmdPipelineBarrier) \
    F(CmdCopyBufferToImage) F(CmdBlitImage) F(QueueSubmit) F(QueueWaitIdle) \
    F(CreateFence) F(DestroyFence) F(ResetFences) F(WaitForFences) \
    F(CreateSemaphore) F(DestroySemaphore) \
    F(CreateWin32SurfaceKHR) F(DestroySurfaceKHR) F(GetPhysicalDeviceSurfaceSupportKHR) \
    F(GetPhysicalDeviceSurfaceCapabilitiesKHR) F(GetPhysicalDeviceSurfaceFormatsKHR) \
    F(CreateSwapchainKHR) F(DestroySwapchainKHR) F(GetSwapchainImagesKHR) \
    F(AcquireNextImageKHR) F(QueuePresentKHR) F(CreateImage) F(DestroyImage) \
    F(GetImageMemoryRequirements) F(BindImageMemory)

typedef struct WinVk {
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
    VkSurfaceKHR surface;
    VkSwapchainKHR swap;
    VkExtent2D extent;
    VkImage *images;
    VkSemaphore *rendered;
    uint32_t semaphores;
    VkImage staging;
    VkDeviceMemory memory;
    uint32_t width, height;
    VkFormat format;
} WinVk;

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
    WPARAM wp;
    LPARAM lp;
    RECT client;
} WinVkEvent;

typedef struct WinVkWindow {
    HANDLE ready;
    HWND hwnd;
    LONG complete, refs;
    EventNotifier notify;
    WinVkEvent fifo[256];
    unsigned head, tail;
    bool overflow;

    /* QEMU main loop only */
    QemuConsole *con;
    QKbdState *kbd;
    uint32_t buttons;
    int x, y;
    bool positioned;
} WinVkWindow;

static void wv_unref_window(WinVkWindow *w)
{
    if (!InterlockedDecrement(&w->refs)) {
        event_notifier_cleanup(&w->notify);
        CloseHandle(w->ready);
        g_free(w);
    }
}

static void wv_buttons(WinVkWindow *w, uint32_t state)
{
    static uint32_t map[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT] = MK_LBUTTON,
        [INPUT_BUTTON_MIDDLE] = MK_MBUTTON,
        [INPUT_BUTTON_RIGHT] = MK_RBUTTON,
    };

    qemu_input_update_buttons(w->con, map, w->buttons, state);
    w->buttons = state;
}

static void wv_lift(WinVkWindow *w)
{
    qkbd_state_lift_all_keys(w->kbd);
    wv_buttons(w, 0);
    w->positioned = false;
    qemu_input_event_sync();
}

static void wv_drain(EventNotifier *notify)
{
    WinVkWindow *w = container_of(notify, WinVkWindow, notify);
    unsigned tail;

    event_notifier_test_and_clear(notify);
    tail = qatomic_load_acquire(&w->tail);
    while (w->head != tail) {
        WinVkEvent e = w->fifo[w->head];
        unsigned code;
        InputButton wheel;
        int x = (short)LOWORD(e.lp), y = (short)HIWORD(e.lp);

        qatomic_store_release(&w->head, (w->head + 1) % ARRAY_SIZE(w->fifo));
        switch (e.msg) {
        case WM_KILLFOCUS:
            wv_lift(w);
            continue;
        case WM_CAPTURECHANGED:
            wv_buttons(w, 0);
            break;
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
            code = (HIWORD(e.lp) & 0x7f) | ((e.lp & (1 << 24)) ? 0x80 : 0);
            code = qemu_input_key_number_to_linux(code);
            if (code) {
                qkbd_state_key_event(w->kbd, code,
                                     e.msg == WM_KEYDOWN || e.msg == WM_SYSKEYDOWN);
            }
            continue;
        case WM_MOUSEWHEEL:
            wheel = GET_WHEEL_DELTA_WPARAM(e.wp) > 0 ?
                    INPUT_BUTTON_WHEEL_UP : INPUT_BUTTON_WHEEL_DOWN;
            qemu_input_queue_btn(w->con, wheel, true);
            qemu_input_event_sync();
            qemu_input_queue_btn(w->con, wheel, false);
            break;
        default:
            if (qemu_input_is_absolute(w->con)) {
                int xmax = MAX(e.client.right - 1, 1);
                int ymax = MAX(e.client.bottom - 1, 1);
                qemu_input_queue_abs(w->con, INPUT_AXIS_X, CLAMP(x, 0, xmax), 0, xmax);
                qemu_input_queue_abs(w->con, INPUT_AXIS_Y, CLAMP(y, 0, ymax), 0, ymax);
            } else if (w->positioned) {
                qemu_input_queue_rel(w->con, INPUT_AXIS_X, x - w->x);
                qemu_input_queue_rel(w->con, INPUT_AXIS_Y, y - w->y);
            }
            w->x = x;
            w->y = y;
            w->positioned = true;
            wv_buttons(w, LOWORD(e.wp));
            break;
        }
        qemu_input_event_sync();
    }
    if (qatomic_xchg(&w->overflow, false)) {
        /* Discard any remaining input after a possibly lost release. */
        tail = qatomic_load_acquire(&w->tail);
        qatomic_store_release(&w->head, tail);
        wv_lift(w);
    }
}

static void wv_post(WinVkWindow *w, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    unsigned next = (w->tail + 1) % ARRAY_SIZE(w->fifo);

    if (next == qatomic_load_acquire(&w->head)) {
        qatomic_set(&w->overflow, true);
    } else {
        WinVkEvent *e = &w->fifo[w->tail];
        *e = (WinVkEvent){ .msg = msg, .wp = wp, .lp = lp };
        GetClientRect(hwnd, &e->client);
        qatomic_store_release(&w->tail, next);
    }
    event_notifier_set(&w->notify);
}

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
    case WM_CLOSE:
        /* The next FLUSH retires the surface before replacing this HWND. */
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_APP:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
        SetCapture(hwnd);
        wv_post(w, hwnd, msg, wp, lp);
        return 0;
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
        wv_post(w, hwnd, msg, wp, lp);
        if (!(wp & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON))) {
            ReleaseCapture();
        }
        return 0;
    case WM_CAPTURECHANGED:
    case WM_KILLFOCUS:
        wv_post(w, hwnd, msg, 0, 0);
        return 0;
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        if (wp == VK_F4) {
            break; /* retain host Alt+F4 */
        }
        /* fall through */
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_MOUSEMOVE:
    case WM_MOUSEWHEEL:
        wv_post(w, hwnd, msg, wp, lp);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI wv_pump(void *opaque)
{
    WinVkWindow *w = opaque;
    WNDCLASSW wc = {
        .lpfnWndProc = wv_proc, .hInstance = GetModuleHandleW(NULL),
        .hCursor = LoadCursor(NULL, IDC_ARROW),
        .lpszClassName = L"WINQ-Vulkan",
    };
    MSG msg;
    HWND hwnd = NULL;

    if (RegisterClassW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        hwnd = CreateWindowExW(0, wc.lpszClassName, L"WINQ Vulkan",
                               WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT,
                               CW_USEDEFAULT, 960, 640, NULL, NULL, wc.hInstance,
                               w);
    }
    w->hwnd = hwnd;
    if (InterlockedExchange(&w->complete, 1)) {
        /* Creator timed out before this window became ready. */
        if (hwnd) {
            DestroyWindow(hwnd);
        }
    } else {
        SetEvent(w->ready);
        while (hwnd && GetMessageW(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    wv_unref_window(w);
    return 0;
}

static void wv_drop_swap(WinVk *s)
{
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
        event_notifier_set_handler(&s->window->notify, NULL);
        wv_lift(s->window);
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
        if (s->hwnd) {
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

static void wv_detach(VirtIOGPU *g, uint32_t scanout_id)
{
    WinVk *s = VIRTIO_GPU_GL(g)->win_vk;

    if (!scanout_id && s && s->window) {
        wv_drop_window(s);
    }
}

static bool wv_window(WinVk *s)
{
    VkBool32 present;
    VkSurfaceFormatKHR formats[32];
    uint32_t n = ARRAY_SIZE(formats);
    VkFormatProperties features;

    WinVkWindow *w = g_new0(WinVkWindow, 1);

    w->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!w->ready) {
        g_free(w);
        return false;
    }
    w->refs = 2; /* one for QEMU, one for wv_pump */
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

    if (s->hwnd && !IsWindowVisible(s->hwnd)) {
        wv_drop_window(s);
    }
    if (!s->surface && !wv_window(s)) {
        wv_drop_window(s);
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
        if (memcmp(uuid, id.deviceUUID, 16) == 0 &&
            memcmp(driver, id.driverUUID, 16) == 0) {
            s->gpu = devices[i];
            memcpy(s->uuid, uuid, 16);
            memcpy(s->driver, driver, 16);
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

static void wv_destroy(WinVk *s)
{
    wv_drop_window(s);
    if (s->dev) {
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

static void wv_release(VirtIOGPU *g, struct virtio_gpu_virgl_resource *res)
{
    if (res->vk_buffer) {
        VirtIOGPUGL *gl = VIRTIO_GPU_GL(g);
        WinVk *s = gl->win_vk;

        s->DestroyBuffer(s->dev, res->vk_buffer, NULL);
        s->FreeMemory(s->dev, res->vk_memory, NULL);
        res->vk_buffer = NULL;
        res->vk_memory = NULL;
        if (!--s->refs) {
            g_clear_pointer(&gl->win_vk, wv_destroy);
        }
    }
}

static bool wv_bind(WinVk *s, struct virtio_gpu_virgl_resource *res,
                    HANDLE handle, uint64_t size, uint32_t type)
{
    VkMemoryDedicatedRequirements dedicated = {
        WV_TYPE(MEMORY_DEDICATED_REQUIREMENTS),
    };
    VkMemoryRequirements2 req = {
        WV_TYPE(MEMORY_REQUIREMENTS_2), .pNext = &dedicated,
    };

    if (size < res->allocation || type >= VK_MAX_MEMORY_TYPES) {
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

static VkFormat wv_format(const struct virtio_gpu_framebuffer *fb)
{
    switch (fb->format) {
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

static bool wv_import(VirtIOGPU *g, struct virtio_gpu_virgl_resource *res,
                      const struct virtio_gpu_framebuffer *fb)
{
    typedef int (*ExportMemory)(uint32_t, void **, uint8_t *, uint8_t *,
                                uint64_t *, uint32_t *);
    HMODULE dll = GetModuleHandleW(L"libvirglrenderer-1.dll");
    ExportMemory export_memory = dll ? (ExportMemory)(void *)GetProcAddress(
        dll, "virgl_renderer_export_win32_memory") : NULL;
    VirtIOGPUGL *gl = VIRTIO_GPU_GL(g);
    WinVk *s = gl->win_vk;
    uint8_t uuid[16], driver[16];
    uint32_t type;
    uint64_t size;
    HANDLE handle;
    bool ok = false;

    if (fb->stride % 4 || fb->offset % 4 || !wv_format(fb)) {
        return false;
    }
    uint64_t end = fb->offset + (uint64_t)fb->stride * fb->height;
    if (res->vk_buffer) {
        return end <= res->allocation;
    }
    res->allocation = end;
    if (!export_memory ||
        export_memory(res->base.resource_id, &handle, uuid, driver, &size, &type)) {
        error_report("winq-vk: no external allocation for blob %u",
                     res->base.resource_id);
        return false;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "winq-vk: blob=%u size=%" PRIu64
                  " type=%u format=%x stride=%u offset=%u\n", res->base.resource_id,
                  size, type, fb->format, fb->stride, fb->offset);
    if (!s) {
        s = gl->win_vk = g_new0(WinVk, 1);
        s->con = g->parent_obj.scanout[0].con;
        if (!wv_init(s, uuid, driver)) {
            goto out;
        }
    }
    if (memcmp(uuid, s->uuid, 16) || memcmp(driver, s->driver, 16)) {
        error_report("winq-vk: adapter change while scanout buffers are live");
        goto out;
    }
    ok = wv_bind(s, res, handle, size, type);
    res->allocation = size;
    if (ok) {
        s->refs++;
    } else {
        s->DestroyBuffer(s->dev, res->vk_buffer, NULL);
        s->FreeMemory(s->dev, res->vk_memory, NULL);
        res->vk_buffer = NULL;
        res->vk_memory = NULL;
    }
out:
    CloseHandle(handle);
    if (!s->refs) {
        g_clear_pointer(&gl->win_vk, wv_destroy);
    }
    return ok;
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

static bool wv_frame(WinVk *s, VkBuffer buffer,
                     const struct virtio_gpu_scanout *out)
{
    VkBufferMemoryBarrier owner = {
        WV_TYPE(BUFFER_MEMORY_BARRIER), .buffer = buffer, .size = VK_WHOLE_SIZE,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
        .dstQueueFamilyIndex = s->family,
    };
    VkImageSubresourceLayers layer = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    uint32_t i;
    VkResult status;
    VkImage dst;

    if (!wv_swap(s)) {
        return false;
    }
    if (!s->swap) {
        return true; /* minimized */
    }
    if (!wv_staging(s, wv_format(&out->fb), out->width, out->height)) {
        return false;
    }
    WV_CHECK(s->ResetCommandPool(s->dev, s->pool, 0));
    WV_CHECK(s->ResetFences(s->dev, 1, &s->acquired));
    status = s->AcquireNextImageKHR(s->dev, s->swap, 1000000000ULL,
                                    NULL, s->acquired, &i);
    if (status == VK_ERROR_OUT_OF_DATE_KHR) {
        wv_drop_swap(s);
        return true;
    }
    if (status != VK_SUBOPTIMAL_KHR) {
        WV_CHECK(status);
    }
    dst = s->images[i];
    WV_CHECK(s->WaitForFences(s->dev, 1, &s->acquired, VK_TRUE, UINT64_MAX));
    WV_CHECK(s->BeginCommandBuffer(s->cmd, &(VkCommandBufferBeginInfo) {
        WV_TYPE(COMMAND_BUFFER_BEGIN_INFO),
    }));
    s->CmdPipelineBarrier(s->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                          0, NULL, 1, &owner, 0, NULL);
    wv_barrier(s, s->staging, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    s->CmdCopyBufferToImage(s->cmd, buffer, s->staging,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
        &(VkBufferImageCopy) {
            .bufferOffset = out->fb.offset, .bufferRowLength = out->fb.stride / 4,
            .imageSubresource = layer, .imageExtent = { s->width, s->height, 1 },
        });
    owner.srcQueueFamilyIndex = s->family;
    owner.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    owner.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    owner.dstAccessMask = 0;
    s->CmdPipelineBarrier(s->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                          0, NULL, 1, &owner, 0, NULL);
    wv_barrier(s, s->staging, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_ACCESS_TRANSFER_READ_BIT);
    wv_barrier(s, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               0, VK_ACCESS_TRANSFER_WRITE_BIT);
    s->CmdBlitImage(s->cmd, s->staging, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
        &(VkImageBlit) {
            .srcSubresource = layer, .dstSubresource = layer,
            .srcOffsets[1] = { s->width, s->height, 1 },
            .dstOffsets[1] = { s->extent.width, s->extent.height, 1 },
        }, VK_FILTER_NEAREST);
    wv_barrier(s, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    WV_CHECK(s->EndCommandBuffer(s->cmd));
    WV_CHECK(s->QueueSubmit(s->queue, 1, &(VkSubmitInfo) {
        WV_TYPE(SUBMIT_INFO), .commandBufferCount = 1, .pCommandBuffers = &s->cmd,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s->rendered[i],
    }, NULL));
    status = s->QueuePresentKHR(s->queue, &(VkPresentInfoKHR) {
        WV_TYPE(PRESENT_INFO_KHR), .swapchainCount = 1,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s->rendered[i],
        .pSwapchains = &s->swap, .pImageIndices = &i,
    });
    /* Complete the buffer read before acknowledging FLUSH, even on resize. */
    WV_CHECK(s->QueueWaitIdle(s->queue));
    if (status == VK_ERROR_OUT_OF_DATE_KHR || status == VK_SUBOPTIMAL_KHR) {
        wv_drop_swap(s);
    } else {
        WV_CHECK(status);
    }
    return true;
}
#undef WV_FUNCS
#undef WV_TYPE
#undef WV_CHECK
#undef WV_HANDLE
