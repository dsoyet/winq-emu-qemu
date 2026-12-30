/*
 * Win32 Unicode text peer for qemu-vdagent.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "ui/console.h"
#include "ui/win32-vulkan.h"
#include "win32-clipboard.h"

#define MAX_TEXT MiB
#define CLIP QEMU_CLIPBOARD_SELECTION_CLIPBOARD
#define TEXT_TYPE QEMU_CLIPBOARD_TYPE_TEXT

struct Win32Clipboard {
    QemuClipboardPeer peer;
    QemuClipboardPeer *guest;
    LONG refs;

    /* Only exchange snapshots here. Never call clipboard APIs under lock. */
    SRWLOCK lock;
    QEMUBH *publish;
    HWND hwnd;
    char *to_guest;  /* NULL = no work, "" = release */
    char *to_host;
    unsigned generation;
};

/* Worker only. Limit the scan even if a clipboard producer omitted the NUL. */
static char *read_text(void)
{
    HANDLE mem = GetClipboardData(CF_UNICODETEXT);
    size_t limit = mem ? MIN(GlobalSize(mem) / sizeof(WCHAR), 2 * MAX_TEXT + 1) : 0;
    const WCHAR *wide = limit ? GlobalLock(mem) : NULL;
    char *text = NULL;
    size_t len;
    int n;

    if (!wide) {
        return NULL;
    }
    len = wcsnlen(wide, limit);
    if (len && len < limit) {
        n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, len,
                                NULL, 0, NULL, NULL);
        if (n > 0 && n <= 2 * MAX_TEXT) {
            text = g_malloc(n + 1);
            if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, len,
                                    text, n, NULL, NULL) != n) {
                g_clear_pointer(&text, g_free);
            }
        }
    }
    GlobalUnlock(mem);
    if (text) {
        size_t j = 0;

        text[n] = 0;
        for (int i = 0; i < n; i++) {
            if (text[i] != '\r' || text[i + 1] != '\n') {
                text[j++] = text[i];
            }
        }
        text[j] = 0;
        if (j > MAX_TEXT) {
            g_clear_pointer(&text, g_free);
        }
    }
    return text;
}

/* Validate before opening or emptying the clipboard. Expand LF to CRLF. */
static HGLOBAL make_text(const char *text)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
    int size = n;
    HGLOBAL mem;
    WCHAR *wide;

    if (!n) {
        return NULL;
    }
    for (int i = 0; text[i]; i++) {
        if (text[i] == '\n' && (!i || text[i - 1] != '\r')) {
            size++;
        }
    }
    mem = GlobalAlloc(GMEM_MOVEABLE, size * sizeof(WCHAR));
    wide = mem ? GlobalLock(mem) : NULL;
    if (!wide || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                      text, -1, wide, n)) {
        if (wide) {
            GlobalUnlock(mem);
        }
        GlobalFree(mem);
        return NULL;
    }
    while (size > n) {
        WCHAR c = wide[--n];

        wide[--size] = c;
        if (c == '\n' && (!n || wide[n - 1] != '\r')) {
            wide[--size] = '\r';
        }
    }
    GlobalUnlock(mem);
    return mem;
}

/* Only the main loop touches QEMU clipboard objects. */
static void publish_host(void *opaque)
{
    Win32Clipboard *cb = opaque;
    g_autofree char *text = NULL;

    AcquireSRWLockExclusive(&cb->lock);
    text = g_steal_pointer(&cb->to_guest);
    ReleaseSRWLockExclusive(&cb->lock);
    if (!text) {
        return;
    }
    if (*text) {
        g_autoptr(QemuClipboardInfo) info =
            qemu_clipboard_info_new(&cb->peer, CLIP);

        qemu_clipboard_set_data(&cb->peer, info, TEXT_TYPE,
                                strlen(text), text, true);
    } else {
        qemu_clipboard_peer_release(&cb->peer, CLIP);
    }
}

static void guest_changed(Notifier *notifier, void *data)
{
    Win32Clipboard *cb = container_of(notifier, Win32Clipboard, peer.notifier);
    QemuClipboardNotify *notify = data;
    QemuClipboardInfo *info;
    QemuClipboardContent *content;
    char *text = NULL;

    if (notify->type != QEMU_CLIPBOARD_UPDATE_INFO) {
        return;
    }
    info = notify->info;
    if (info->selection != CLIP ||
        (info->owner != cb->guest &&
         (info->owner || !qemu_clipboard_peer_owns(cb->guest, CLIP)))) {
        return;
    }
    content = &info->types[TEXT_TYPE];
    if (!content->available) {
        text = g_strdup("");
    } else if (content->data) {
        const char *bytes = content->data;
        size_t len = content->size;

        /* Accept an optional final NUL, never truncate an embedded one. */
        if (len && !bytes[len - 1]) {
            len--;
        }
        if (len > MAX_TEXT || memchr(bytes, 0, len)) {
            return;
        }
        text = g_strndup(bytes, len);
    }

    AcquireSRWLockExclusive(&cb->lock);
    cb->generation++;
    g_clear_pointer(&cb->to_guest, g_free);
    g_free(cb->to_host);
    cb->to_host = text;
    if (text && cb->hwnd) {
        PostMessageW(cb->hwnd, WM_APP, 0, 0);
    }
    ReleaseSRWLockExclusive(&cb->lock);
    if (!text) {
        qemu_clipboard_request(info, TEXT_TYPE);
    }
}

static bool open_clipboard(HWND hwnd)
{
    for (int i = 0; i < 6; i++) {
        if (i) {
            Sleep(5 << i);
        }
        if (OpenClipboard(hwnd)) {
            return true;
        }
    }
    return false;
}

static void sync_clipboard(Win32Clipboard *cb, HWND hwnd, DWORD *sequence,
                           bool initial)
{
    g_autofree char *incoming = NULL;
    g_autofree char *outgoing = NULL;
    HGLOBAL mem = NULL;
    unsigned generation;
    bool current, owned;

    AcquireSRWLockExclusive(&cb->lock);
    generation = cb->generation;
    incoming = g_steal_pointer(&cb->to_host);
    ReleaseSRWLockExclusive(&cb->lock);

    if (incoming && *incoming) {
        mem = make_text(incoming);
        if (!mem) {
            return;
        }
    } else if (!incoming && (initial ? generation != 0 :
                             *sequence == GetClipboardSequenceNumber())) {
        return;
    }
    if (!open_clipboard(hwnd)) {
        GlobalFree(mem);
        return;
    }

    AcquireSRWLockShared(&cb->lock);
    current = cb->publish && cb->generation == generation;
    ReleaseSRWLockShared(&cb->lock);
    owned = GetClipboardOwner() == hwnd;
    if (current) {
        /* A newer local copy while we waited takes precedence. */
        if (incoming && (owned || initial ||
                         *sequence == GetClipboardSequenceNumber())) {
            if (mem) {
                g_autofree char *previous = owned ? read_text() : NULL;

                if ((!previous || strcmp(previous, incoming)) &&
                    EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, mem)) {
                    mem = NULL; /* ownership transferred to the system */
                }
            } else if (owned) {
                EmptyClipboard();
            }
        } else if (!owned) {
            outgoing = read_text();
            if (!outgoing) {
                outgoing = g_strdup("");
            }
        }
        *sequence = GetClipboardSequenceNumber();
    }
    CloseClipboard();
    GlobalFree(mem);

    if (outgoing) {
        AcquireSRWLockExclusive(&cb->lock);
        if (cb->publish && generation == cb->generation) {
            g_free(cb->to_guest);
            cb->to_guest = g_steal_pointer(&outgoing);
            qemu_bh_schedule(cb->publish);
        }
        ReleaseSRWLockExclusive(&cb->lock);
    }
}

static void clipboard_unref(Win32Clipboard *cb)
{
    if (!InterlockedDecrement(&cb->refs)) {
        g_free(cb->to_host);
        g_free(cb->to_guest);
        g_free(cb);
    }
}

/* A message-only window isolates clipboard contention and delayed-rendering
 * clients from both the Vulkan HWND and the main loop. */
static DWORD WINAPI clipboard_worker(void *opaque)
{
    Win32Clipboard *cb = opaque;
    HWND hwnd = CreateWindowW(L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                              NULL, GetModuleHandleW(NULL), NULL);
    DWORD sequence = GetClipboardSequenceNumber();
    MSG msg;
    bool active;

    if (!hwnd || !AddClipboardFormatListener(hwnd)) {
        warn_report("win32-clipboard: cannot start listener");
        goto done;
    }
    AcquireSRWLockExclusive(&cb->lock);
    active = cb->publish != NULL;
    cb->hwnd = hwnd;
    ReleaseSRWLockExclusive(&cb->lock);
    if (active) {
        sync_clipboard(cb, hwnd, &sequence, true);
        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            if (msg.hwnd == hwnd && msg.message == WM_CLOSE) {
                break;
            }
            if (msg.hwnd == hwnd && (msg.message == WM_APP ||
                                     msg.message == WM_CLIPBOARDUPDATE)) {
                sync_clipboard(cb, hwnd, &sequence, false);
            } else {
                DispatchMessageW(&msg);
            }
        }
    }
    AcquireSRWLockExclusive(&cb->lock);
    cb->hwnd = NULL;
    ReleaseSRWLockExclusive(&cb->lock);
    RemoveClipboardFormatListener(hwnd);
done:
    if (hwnd) {
        DestroyWindow(hwnd);
    }
    clipboard_unref(cb);
    return 0;
}

Win32Clipboard *win32_clipboard_start(QemuClipboardPeer *guest)
{
    Win32Clipboard *cb;
    HANDLE thread;

    if (!win_vk_enabled(qemu_console_lookup_default())) {
        return NULL;
    }
    cb = g_new0(Win32Clipboard, 1);
    cb->guest = guest;
    cb->refs = 2;
    cb->publish = qemu_bh_new(publish_host, cb);
    cb->peer.name = "win32-clipboard";
    cb->peer.notifier.notify = guest_changed;
    qemu_clipboard_peer_register(&cb->peer);
    thread = CreateThread(NULL, 0, clipboard_worker, cb, 0, NULL);
    if (!thread) {
        warn_report("win32-clipboard: cannot start worker");
        clipboard_unref(cb);
        win32_clipboard_stop(cb);
        return NULL;
    }
    CloseHandle(thread);
    return cb;
}

void win32_clipboard_stop(Win32Clipboard *cb)
{
    if (!cb) {
        return;
    }
    qemu_clipboard_peer_unregister(&cb->peer);
    AcquireSRWLockExclusive(&cb->lock);
    qemu_bh_delete(cb->publish);
    cb->publish = NULL;
    cb->generation++;
    if (cb->hwnd) {
        PostMessageW(cb->hwnd, WM_CLOSE, 0, 0);
    }
    ReleaseSRWLockExclusive(&cb->lock);
    /* A delayed renderer may still own the worker. Do not wait in the BQL. */
    clipboard_unref(cb);
}
