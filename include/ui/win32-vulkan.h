/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UI_WIN32_VULKAN_H
#define UI_WIN32_VULKAN_H

typedef struct WinVk WinVk;
typedef struct WinVkBuffer WinVkBuffer;

typedef struct WinVkFrame {
    pixman_format_code_t format;
    uint32_t width, height, stride, offset;
} WinVkFrame;

bool win_vk_enabled(QemuConsole *con);
bool win_vk_select(WinVk *s, pixman_format_code_t format);
bool win_vk_failed(QemuConsole *con);
void win_vk_set_cleanup(QemuConsole *con, void (*cleanup)(void *),
                        void *opaque);
void win_vk_detach(WinVk *s);
void win_vk_release(WinVk **owner, WinVkBuffer **buffer);
/* The caller retains the exported NT handle. */
bool win_vk_import(WinVk **owner, QemuConsole *con, WinVkBuffer **buffer,
                   HANDLE handle, uint8_t uuid[16], uint8_t driver[16],
                   uint64_t size, uint32_t type);
bool win_vk_present(WinVk *s, WinVkBuffer *buffer, const WinVkFrame *frame);

#endif
