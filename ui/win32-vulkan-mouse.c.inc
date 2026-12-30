/*
 * Native Win32 mouse and guest cursor for the Vulkan display.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* The guest may rewrite the same cursor buffer on its next UPDATE_CURSOR.
 * Coalesce DCL callbacks without ever waiting for HWND dispatch under BQL. */
static void wv_publish_cursor(WinVkWindow *w)
{
    bool post = !w->cursor_posted;

    w->cursor_posted = true;
    ReleaseSRWLockExclusive(&w->cursor_lock);
    if (post && !PostMessageW(w->hwnd, WV_CURSOR, 0, 0)) {
        AcquireSRWLockExclusive(&w->cursor_lock);
        w->cursor_posted = false;
        ReleaseSRWLockExclusive(&w->cursor_lock);
    }
}

static void wv_cursor_define(DisplayChangeListener *dcl, QEMUCursor *c)
{
    WinVkWindow *w = container_of(dcl, WinVk, dcl)->window;
    QEMUCursor *copy = g_memdup2(c, sizeof(*c) +
                                 (size_t)c->width * c->height * sizeof(*c->data));
    QEMUCursor *old;

    AcquireSRWLockExclusive(&w->cursor_lock);
    old = w->pending_shape;
    w->pending_shape = copy;
    wv_publish_cursor(w);
    g_free(old);
}

static void wv_mouse_set(DisplayChangeListener *dcl, int x, int y, bool on)
{
    WinVkWindow *w = container_of(dcl, WinVk, dcl)->window;

    AcquireSRWLockExclusive(&w->cursor_lock);
    w->pending_position = (POINT){ x, y };
    w->pending_visible = on;
    wv_publish_cursor(w);
}

/* Everything below runs exclusively on the HWND thread. */
static HCURSOR wv_create_sprite(const QEMUCursor *c, int width, int height)
{
    BITMAPV4HEADER header = {
        .bV4Size = sizeof(header), .bV4Width = width, .bV4Height = -height,
        .bV4Planes = 1, .bV4BitCount = 32, .bV4V4Compression = BI_BITFIELDS,
        .bV4RedMask = 0xff0000, .bV4GreenMask = 0xff00,
        .bV4BlueMask = 0xff, .bV4AlphaMask = 0xff000000,
    };
    ICONINFO ii = {
        .xHotspot = CLAMP(MulDiv(c->hot_x, width, c->width), 0, width - 1),
        .yHotspot = CLAMP(MulDiv(c->hot_y, height, c->height), 0, height - 1),
    };
    HCURSOR sprite = NULL;
    size_t bytes = DIV_ROUND_UP(width, 16) * 2 * height;
    g_autofree uint8_t *mask = g_malloc(bytes);
    void *bits;

    /* Top-down ARGB, including a transparent AND mask for alpha-zero shapes. */
    memset(mask, 0xff, bytes);
    ii.hbmMask = CreateBitmap(width, height, 1, 1, mask);
    ii.hbmColor = CreateDIBSection(NULL, (BITMAPINFO *)&header, DIB_RGB_COLORS,
                                  &bits, NULL, 0);
    if (ii.hbmMask && ii.hbmColor) {
        uint32_t *dst = bits;

        for (int y = 0; y < height; y++) {
            int row = (y * c->height / height) * c->width;

            for (int x = 0; x < width; x++) {
                *dst++ = c->data[row + x * c->width / width];
            }
        }
        sprite = CreateIconIndirect(&ii);
    }
    DeleteObject(ii.hbmMask);
    DeleteObject(ii.hbmColor);
    return sprite;
}

static void wv_drop_sprite(WinVkWindow *w)
{
    if (w->sprite) {
        if (GetCursor() == w->sprite) {
            SetCursor(NULL);
        }
        DestroyCursor(w->sprite);
        w->sprite = NULL;
    }
}

static void wv_scale_sprite(WinVkWindow *w, SIZE guest, RECT image)
{
    const QEMUCursor *c = w->shape;
    int width, height;

    if (!c || !c->width || !c->height || guest.cx <= 0 || guest.cy <= 0 ||
        IsRectEmpty(&image)) {
        return;
    }
    width = CLAMP(MulDiv(c->width, image.right - image.left, guest.cx), 1, 512);
    height = CLAMP(MulDiv(c->height, image.bottom - image.top, guest.cy), 1, 512);
    if (!w->sprite || width != w->sprite_size.cx || height != w->sprite_size.cy) {
        wv_drop_sprite(w);
        w->sprite = wv_create_sprite(c, width, height);
        w->sprite_size = (SIZE){ width, height };
    }
}

/* With a software pointer the guest pixels already include the cursor. */
static void wv_set_cursor(WinVkWindow *w, HWND hwnd)
{
    POINT p;
    RECT client, image;

    if (!GetCursorPos(&p) || (GetCapture() != hwnd && WindowFromPoint(p) != hwnd)
        || !ScreenToClient(hwnd, &p) || !GetClientRect(hwnd, &client) ||
        !PtInRect(&client, p)) {
        return;
    }
    image = wv_viewport(w, client.right, client.bottom);
    if (w->running && GetFocus() == hwnd &&
        (w->grabbed || (w->absolute && PtInRect(&image, p)))) {
        SetCursor(w->visible ? w->sprite : NULL);
    } else {
        SetCursor(LoadCursor(NULL, IDC_ARROW));
    }
}

static void wv_ungrab(WinVkWindow *w, HWND hwnd)
{
    RECT clip;

    if (!w->grabbed && !w->armed && !w->held) {
        return;
    }
    w->grabbed = w->armed = w->raw_positioned = false;
    w->held = 0;
    if (w->raw) {
        RAWINPUTDEVICE mouse = { 1, 2, RIDEV_REMOVE, NULL };

        RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
        w->raw = false;
    }
    /* ClipCursor is shared across the desktop. Only undo our own clip. */
    if (!IsRectEmpty(&w->clip) && GetClipCursor(&clip) &&
        EqualRect(&clip, &w->clip)) {
        ClipCursor(NULL);
    }
    SetRectEmpty(&w->clip);
    if (GetCapture() == hwnd) {
        ReleaseCapture();
    }
    wv_set_cursor(w, hwnd);
    wv_post(w, hwnd, WM_CAPTURECHANGED, 0, 0);
}

static void wv_reset_host(WinVkWindow *w, HWND hwnd)
{
    wv_reset_keys(w);
    wv_ungrab(w, hwnd);
    SetCursor(LoadCursor(NULL, IDC_ARROW));
    wv_post(w, hwnd, WM_KILLFOCUS, 0, 0);
}

static void wv_reclip(WinVkWindow *w, HWND hwnd)
{
    RECT image = wv_mouse_rect(w, hwnd);
    SIZE guest = wv_guest_size(w);

    if (IsIconic(hwnd)) {
        wv_reset_host(w, hwnd);
        return;
    }
    wv_scale_sprite(w, guest, image);
    if (w->grabbed) {
        RECT clip = image;
        POINT p;

        if (GetFocus() != hwnd || IsRectEmpty(&image) ||
            guest.cx <= 0 || guest.cy <= 0) {
            wv_ungrab(w, hwnd);
            return;
        }
        MapWindowPoints(hwnd, NULL, (POINT *)&clip, 2);
        if (w->visible) {
            p.x = clip.left + MulDiv(CLAMP(w->position.x, 0, guest.cx - 1),
                                     clip.right - clip.left - 1,
                                     MAX(guest.cx - 1, 1));
            p.y = clip.top + MulDiv(CLAMP(w->position.y, 0, guest.cy - 1),
                                    clip.bottom - clip.top - 1,
                                    MAX(guest.cy - 1, 1));
        } else {
            p.x = (clip.left + clip.right) / 2;
            p.y = (clip.top + clip.bottom) / 2;
        }
        /* Raw Input remains unbounded even with the native cursor pinned at
         * the guest hotspot. This also avoids feeding host warps back as
         * motion. Legacy fallback needs space for WM_MOUSEMOVE deltas. */
        if (w->raw) {
            clip = (RECT){ p.x, p.y, p.x + 1, p.y + 1 };
        }
        if (!MonitorFromPoint(p, MONITOR_DEFAULTTONULL) || !ClipCursor(&clip)) {
            wv_ungrab(w, hwnd);
            return;
        }
        w->clip = clip;
        if (!w->raw) {
            w->anchor = p;
            SetCursorPos(p.x, p.y);
        }
    }
    wv_set_cursor(w, hwnd);
}

static void wv_apply_cursor(WinVkWindow *w, HWND hwnd)
{
    QEMUCursor *shape;

    AcquireSRWLockExclusive(&w->cursor_lock);
    shape = w->pending_shape;
    w->pending_shape = NULL;
    w->position = w->pending_position;
    w->visible = w->pending_visible;
    w->cursor_posted = false;
    ReleaseSRWLockExclusive(&w->cursor_lock);
    if (shape) {
        wv_drop_sprite(w);
        g_free(w->shape);
        w->shape = shape;
    }
    if (!IsIconic(hwnd)) {
        wv_reclip(w, hwnd);
    }
}

static void wv_mouse(WinVkWindow *w, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    POINT p = { (short)LOWORD(lp), (short)HIWORD(lp) };
    RECT image = wv_mouse_rect(w, hwnd);
    bool wheel = msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL;
    bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
                msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN;
    bool inside;

    if (!w->running || GetFocus() != hwnd || IsIconic(hwnd)) {
        return;
    }
    if (wheel) {
        ScreenToClient(hwnd, &p);
        lp = MAKELPARAM(p.x, p.y);
    }
    inside = PtInRect(&image, p);
    if (!w->absolute && !w->grabbed) {
        /* Consume the complete first click, including its release. */
        if (inside && msg == WM_LBUTTONDOWN) {
            SetCapture(hwnd);
            w->armed = GetCapture() == hwnd;
        } else if (w->armed && msg == WM_LBUTTONUP) {
            RAWINPUTDEVICE mouse = { 1, 2, 0, hwnd };

            if (!inside || GetCapture() != hwnd) {
                wv_ungrab(w, hwnd);
                return;
            }
            w->armed = false;
            w->grabbed = true;
            w->raw = w->native && RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
            wv_reclip(w, hwnd);
        }
        return;
    }
    if (w->absolute && !inside && !w->held) {
        return;
    }
    if (down || wheel) {
        wv_flush_modifiers(w, hwnd);
    }
    if (wheel) {
        if (w->absolute) {
            wv_post(w, hwnd, WM_MOUSEMOVE, w->held, lp);
        }
        wv_post(w, hwnd, msg, wp, lp);
        return;
    }
    if (msg == WM_MOUSEMOVE && w->grabbed) {
        if (!w->raw && ClientToScreen(hwnd, &p) &&
            (p.x != w->anchor.x || p.y != w->anchor.y)) {
            wv_post(w, hwnd, WM_INPUT, p.x - w->anchor.x, p.y - w->anchor.y);
            SetCursorPos(w->anchor.x, w->anchor.y);
        }
        return;
    }
    if (down) {
        if (w->absolute && !w->held) {
            SetCapture(hwnd);
            if (GetCapture() != hwnd) {
                return;
            }
        }
        /* Only a fresh down can reassert a button after lost capture. */
        if (msg == WM_XBUTTONDOWN) {
            w->held |= HIWORD(wp) == XBUTTON1 ? MK_XBUTTON1 : MK_XBUTTON2;
        } else {
            w->held |= msg == WM_LBUTTONDOWN ? MK_LBUTTON :
                       msg == WM_RBUTTONDOWN ? MK_RBUTTON : MK_MBUTTON;
        }
    }
    w->held &= LOWORD(wp);
    wv_post(w, hwnd, WM_MOUSEMOVE, w->held, lp);
    if (w->absolute && !w->held && GetCapture() == hwnd) {
        ReleaseCapture();
        wv_set_cursor(w, hwnd);
    }
}
