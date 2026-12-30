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
    w->pending_grab = w->motion_grab;
    w->pending_visible = on;
    w->pending_motion = true;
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
    if (w->running && ((w->absolute && PtInRect(&image, p)) ||
                       (w->grabbed && GetFocus() == hwnd))) {
        /* The host grab point need not be the guest's click target. */
        SetCursor(w->visible && (w->absolute || w->tracked) ? w->sprite : NULL);
    } else {
        SetCursor(LoadCursor(NULL, IDC_ARROW));
    }
}

static void wv_ungrab(WinVkWindow *w, HWND hwnd)
{
    RECT clip;

    w->reenter = false;
    if (!w->grabbed && !w->armed && !w->held) {
        return;
    }
    w->grabbed = w->armed = w->raw_positioned = false;
    w->tracked = false;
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
        if (w->tracked && w->position.x >= 0 && w->position.x < guest.cx &&
            w->position.y >= 0 && w->position.y < guest.cy) {
            p.x = clip.left + MulDiv(w->position.x,
                                     clip.right - clip.left - 1,
                                     MAX(guest.cx - 1, 1));
            p.y = clip.top + MulDiv(w->position.y,
                                    clip.bottom - clip.top - 1,
                                    MAX(guest.cy - 1, 1));
        } else {
            /* Keep the last physical pin until the guest reports a valid
             * hotspot. Never turn an invalid position into an edge. */
            w->tracked = false;
            p.x = CLAMP(w->anchor.x, clip.left, clip.right - 1);
            p.y = CLAMP(w->anchor.y, clip.top, clip.bottom - 1);
        }
        /* Raw Input remains unbounded even with the native cursor pinned at
         * the guest hotspot. This also avoids feeding host warps back as
         * motion. Legacy fallback needs space for WM_MOUSEMOVE deltas. */
        if (w->raw) {
            clip = (RECT){ p.x, p.y, p.x + 1, p.y + 1 };
        }
        if (!MonitorFromPoint(p, MONITOR_DEFAULTTONULL) ||
            (!EqualRect(&clip, &w->clip) && !ClipCursor(&clip))) {
            wv_ungrab(w, hwnd);
            return;
        }
        w->clip = clip;
        w->anchor = p;
        if (!w->raw) {
            SetCursorPos(p.x, p.y);
        }
    }
    wv_set_cursor(w, hwnd);
}

static void wv_apply_cursor(WinVkWindow *w, HWND hwnd)
{
    QEMUCursor *shape;
    bool motion;

    AcquireSRWLockExclusive(&w->cursor_lock);
    shape = w->pending_shape;
    w->pending_shape = NULL;
    motion = w->pending_motion;
    if (motion) {
        w->position = w->pending_position;
        w->visible = w->pending_visible;
        /* A report queued before the first relative packet reached the
         * input core can update the sprite, but cannot place or release it. */
        w->tracked = w->grabbed && w->visible &&
                     w->pending_grab == w->grab_id;
        w->pending_motion = false;
    }
    w->cursor_posted = false;
    ReleaseSRWLockExclusive(&w->cursor_lock);
    if (shape) {
        wv_drop_sprite(w);
        g_free(w->shape);
        w->shape = shape;
    }
    /* The virtio GPU reports the sprite origin. Venera can report
     * negative coordinates when the hotspot is at the top or left. */
    if (motion && w->shape && w->tracked) {
        const QEMUCursor *c = w->shape;

        if (c->hot_x >= 0 && c->hot_x < c->width &&
            c->hot_y >= 0 && c->hot_y < c->height &&
            w->position.x <= LONG_MAX - c->hot_x &&
            w->position.y <= LONG_MAX - c->hot_y) {
            w->position.x += c->hot_x;
            w->position.y += c->hot_y;
        } else {
            w->tracked = false;
        }
    }
    if (!IsIconic(hwnd)) {
        wv_reclip(w, hwnd);
    }
}

static void wv_grab(WinVkWindow *w, HWND hwnd, POINT point)
{
    RAWINPUTDEVICE mouse = { 1, 2, 0, hwnd };

    if (!ClientToScreen(hwnd, &point)) {
        wv_ungrab(w, hwnd);
        return;
    }
    w->anchor = point;
    w->grab_id++;
    w->grab_time = GetTickCount();
    w->raw_positioned = false;
    w->armed = w->reenter = w->tracked = false;
    w->grabbed = true;
    w->raw = w->native && RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
    wv_reclip(w, hwnd);
}

/* Use only the direction of this packet. The edge and the exit point
 * come from a guest cursor report and the displayed image respectively. */
static void wv_relative(WinVkWindow *w, HWND hwnd, int dx, int dy)
{
    SIZE g = wv_guest_size(w);
    POINT p = w->position;

    if (w->seamless && w->tracked && !w->fullscreen && !w->held &&
        g.cx > 1 && g.cy > 1 && p.x >= 0 && p.x < g.cx &&
        p.y >= 0 && p.y < g.cy) {
        bool left = dx < 0 && p.x == 0;
        bool right = dx > 0 && p.x == g.cx - 1;
        bool top = dy < 0 && p.y == 0;
        bool bottom = dy > 0 && p.y == g.cy - 1;

        if (left || right || top || bottom) {
            RECT r = wv_mouse_rect(w, hwnd);

            if (!IsRectEmpty(&r)) {
                p.x = left ? r.left - 1 : right ? r.right :
                      r.left + MulDiv(p.x, r.right - r.left - 1, g.cx - 1);
                p.y = top ? r.top - 1 : bottom ? r.bottom :
                      r.top + MulDiv(p.y, r.bottom - r.top - 1, g.cy - 1);
                if (ClientToScreen(hwnd, &p) &&
                    MonitorFromPoint(p, MONITOR_DEFAULTTONULL)) {
                    wv_ungrab(w, hwnd);
                    w->reenter = SetCursorPos(p.x, p.y) && w->auto_recapture;
                    return;
                }
            }
        } else if ((dx && (p.x == 0 || p.x == g.cx - 1)) ||
                   (dy && (p.y == 0 || p.y == g.cy - 1))) {
            /* Inward motion cancels this edge until the guest responds. */
            w->tracked = false;
        }
    }
    wv_post(w, hwnd, WM_INPUT, dx, dy);
}

static void wv_mouse(WinVkWindow *w, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    POINT p = { (short)LOWORD(lp), (short)HIWORD(lp) };
    RECT image = wv_mouse_rect(w, hwnd);
    bool wheel = msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL;
    bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
                msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN;
    bool hover = msg == WM_MOUSEMOVE && !w->held &&
                 !(wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON |
                         MK_XBUTTON1 | MK_XBUTTON2));
    bool inside;

    /* Windows delivers hover before activation. Let the tablet track it
     * without accepting background buttons, drags or wheel events. */
    if (!w->running || IsIconic(hwnd) ||
        (GetFocus() != hwnd && !(w->absolute && hover))) {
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
            w->reenter = false;
            SetCapture(hwnd);
            w->armed = GetCapture() == hwnd;
        } else if (w->armed && msg == WM_LBUTTONUP) {
            if (!inside || GetCapture() != hwnd) {
                wv_ungrab(w, hwnd);
                return;
            }
            wv_grab(w, hwnd, p);
        } else if (w->reenter && hover && inside &&
                   GetForegroundWindow() == hwnd) {
            /* Check live coordinates too, ignoring queued pre-warp motion
             * and tiny reversals at the boundary. */
            POINT now;
            InflateRect(&image, -4, -4);
            if (PtInRect(&image, p) && GetCursorPos(&now) &&
                WindowFromPoint(now) == hwnd && ScreenToClient(hwnd, &now) &&
                PtInRect(&image, now)) {
                SetCapture(hwnd);
                if (GetCapture() == hwnd) {
                    wv_grab(w, hwnd, now);
                }
            }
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
        POINT now;

        /* ClipCursor and SetCursorPos can queue legacy motion. Only use
         * live displacement from our pin when Raw Input is unavailable. */
        if (!w->raw && wv_new_motion(w) &&
            ClientToScreen(hwnd, &p) && GetCursorPos(&now) &&
            now.x == p.x && now.y == p.y &&
            (p.x != w->anchor.x || p.y != w->anchor.y)) {
            wv_relative(w, hwnd, p.x - w->anchor.x, p.y - w->anchor.y);
            if (w->grabbed) {
                SetCursorPos(w->anchor.x, w->anchor.y);
            }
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
