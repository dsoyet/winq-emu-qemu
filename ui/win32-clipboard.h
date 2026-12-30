/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UI_WIN32_CLIPBOARD_H
#define UI_WIN32_CLIPBOARD_H

#include "ui/clipboard.h"

typedef struct Win32Clipboard Win32Clipboard;

Win32Clipboard *win32_clipboard_start(QemuClipboardPeer *guest);
void win32_clipboard_stop(Win32Clipboard *cb);

#endif
