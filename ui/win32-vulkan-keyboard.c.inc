/*
 * Win32 Vulkan display, HWND thread keyboard handling.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

static unsigned wv_keycode(WPARAM vk, LPARAM lp)
{
    unsigned scan = LOBYTE(HIWORD(lp));

    /* Pause and Num Lock share scan 0x45. Print Screen varies with Alt,
     * and Windows uses different scan numbers for F13 through F24. */
    if (vk == VK_CANCEL) {
        return KEY_PAUSE; /* Ctrl+Break */
    }
    if (vk == VK_PAUSE || vk == VK_NUMLOCK || vk == VK_SNAPSHOT ||
        (vk >= VK_F13 && vk <= VK_F24) || !scan) {
        return vk < qemu_input_map_win32_to_linux_len ?
               qemu_input_map_win32_to_linux[vk] : 0;
    }
    /* QEMU key numbers use bit 7 for the set 1 E0 prefix. */
    if (scan >= 0x80) {
        return 0;
    }
    if (HIWORD(lp) & KF_EXTENDED) {
        scan |= 0x80;
    }
    return qemu_input_key_number_to_linux(scan);
}

static const unsigned wv_mod_keys[] = {
    KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTALT, KEY_RIGHTALT,
};

enum {
    WV_CTRL = 0x3,
    WV_ALT = 0xc,
};

static void wv_reset_keys(WinVkWindow *w)
{
    w->modifiers = w->pending_modifiers = 0;
}

/* Keep the host shortcut prefixes local until another key or mouse action
 * makes them part of a guest chord. A lone modifier still gets a full tap. */
static void wv_flush_modifiers(WinVkWindow *w, HWND hwnd)
{
    unsigned pending = w->pending_modifiers;

    w->pending_modifiers = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(wv_mod_keys); i++) {
        if (pending & (1u << i)) {
            wv_post(w, hwnd, WM_KEYDOWN, wv_mod_keys[i], 1);
        }
    }
}

/* Windows inserts a left Ctrl immediately before AltGr. */
static bool wv_altgr(HWND hwnd)
{
    DWORD time = GetMessageTime();
    MSG next;

    return PeekMessageW(&next, hwnd, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE) &&
           (next.message == WM_KEYDOWN || next.message == WM_SYSKEYDOWN) &&
           next.wParam == VK_MENU && (HIWORD(next.lParam) & KF_EXTENDED) &&
           next.time == time;
}

static LRESULT wv_key(WinVkWindow *w, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    unsigned code = wv_keycode(wp, lp);
    bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    bool repeat = HIWORD(lp) & KF_REPEAT;
    bool alt = (w->modifiers & WV_ALT) || (HIWORD(lp) & KF_ALTDOWN);

    if (down && alt && !(w->modifiers & WV_CTRL)) {
        if (code == KEY_ENTER || code == KEY_KPENTER) {
            w->pending_modifiers &= ~WV_ALT;
            if (!repeat) {
                PostMessageW(hwnd, WM_APP + 1, 0, 0);
            }
            return 0;
        }
        if (code == KEY_F4 || code == KEY_TAB) {
            w->pending_modifiers &= ~WV_ALT;
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }
    if (!code || !w->running || GetFocus() != hwnd || IsIconic(hwnd)) {
        return 0;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(wv_mod_keys); i++) {
        unsigned bit = 1u << i;

        if (code != wv_mod_keys[i]) {
            continue;
        }
        if (down) {
            if (!repeat && !(w->modifiers & bit) &&
                !(code == KEY_LEFTCTRL && wv_altgr(hwnd))) {
                w->modifiers |= bit;
                w->pending_modifiers |= bit;
            }
            return 0;
        }
        if (!(w->modifiers & bit)) {
            return 0;
        }
        /* Wait for release so Ctrl+Alt+End and guest shortcuts still work. */
        if (w->grabbed && w->modifiers == w->pending_modifiers &&
            (w->pending_modifiers & WV_CTRL) &&
            (w->pending_modifiers & WV_ALT)) {
            wv_reset_keys(w);
            wv_ungrab(w, hwnd);
            return 0;
        }
        wv_flush_modifiers(w, hwnd);
        w->modifiers &= ~bit;
        break;
    }
    if (down || code == KEY_SYSRQ) {
        wv_flush_modifiers(w, hwnd);
    }
    wv_post(w, hwnd, down ? WM_KEYDOWN : WM_KEYUP, code, lp);

    /* When both Shifts were held, Windows can omit the first release. */
    if (!down && (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT)) {
        bool left = code == KEY_LEFTSHIFT;
        if (!(GetKeyState(left ? VK_RSHIFT : VK_LSHIFT) & 0x8000)) {
            wv_post(w, hwnd, WM_KEYUP, left ? KEY_RIGHTSHIFT : KEY_LEFTSHIFT, 0);
        }
    }
    return 0;
}
