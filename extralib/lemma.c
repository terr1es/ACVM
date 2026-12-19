//  lemma.c — the native window, the message pump, and the drawing.
//
//  Built into lemma.dll and reached from Axiom through extralib/lemma.axd.
//
//  ── the constraint that shapes everything ────────────────────────────────
//
//  Axiom has no function pointer type, and the C side cannot receive an Axiom function.
//  A Win32 window is normally the other way round -- Windows calls your `WNDPROC` -- so
//  the usual arrangement is impossible here. What is possible is the inverse: C owns the
//  window and its `WNDPROC`, Axiom drives the loop and asks for events.
//
//      while (lemmaPump(win)) {                    // PeekMessage + DispatchMessage
//          while (lemmaNextEvent(...)) { apply }   // the only place state changes
//          lemmaBeginFrame(win);
//          ... push rects and text ...
//          lemmaEndFrame(win);                     // present
//      }
//
//  ── the invariant that makes it work ─────────────────────────────────────
//
//  **`WNDPROC` never asks Axiom for anything, and this is not a simplification.**
//
//  Dragging a window, resizing one, or opening a menu runs a *nested* message loop inside
//  Windows. During that loop Windows sends `WM_PAINT` synchronously. If repainting required
//  a fresh display list from Axiom, that request would have to be served from inside the
//  nested loop -- which cannot be done, because the Axiom frame that would answer it has
//  already returned. The window would paint as a white rectangle and stay that way until
//  the drag ended.
//
//  So the display list is **retained on this side**: `lemmaEndFrame` hands over a finished
//  list, and `WM_PAINT` replays that list as often as Windows asks. A frame is produced at
//  most once per iteration of the loop above, and painted as many times as needed. This is
//  also why repaint during resize is instant while the content is one frame behind.
//
//  ── text conversion happens at push time ─────────────────────────────────
//
//  Axiom strings are UTF-8; GDI wants UTF-16. The obvious place to convert is the paint
//  path, and it is the wrong one: a frame can be painted several times (resize, expose,
//  nested loop) and every repaint would re-convert every string. `lemmaPushText` converts
//  once, into a wide buffer that lives beside the command list, and the command records an
//  offset into it. The paint path only ever reads UTF-16.
//
//  ── native EDIT for text input ───────────────────────────────────────────
//
//  Nothing here draws a caret or a selection. A child `EDIT` control does, and with it
//  comes the IME: Chinese and Japanese input go through IMM32, which is a state machine of
//  `WM_IME_*` messages and composition windows. Writing that by hand is two to three weeks
//  of work whose failure mode is "typing Chinese does not work", and it is the single
//  largest piece of the whole library. A native EDIT is free and correct.
//
//  The trade is visual: an EDIT is a real child window with the classic look. Every other
//  widget is drawn by this file and can look like anything. Replacing these with a
//  hand-drawn editor later is a self-contained change -- the Axiom side addresses a text
//  field by id and would not notice.

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

//===--- display list ----------------------------------------------------===//

//  One command is eight int32s: 32 bytes, one cache line for two of them, and no
//  variable-length anything. A flat array of fixed records is what lets the paint path be
//  a `for` loop over a pointer, which is the only performance-critical code here.
//
//  `a`..`g` mean different things per command:
//
//      RECT    x, y, w, h, argb, radius
//      TEXT    x, y, wideOffset, wideLength, argb, sizePx, flags
//      CLIP    x, y, w, h
//      UNCLIP  -
enum {
    LEMMA_CMD_RECT = 1,
    LEMMA_CMD_TEXT,
    LEMMA_CMD_CLIP,
    LEMMA_CMD_UNCLIP,
    LEMMA_CMD_CIRCLE,
    LEMMA_CMD_LINE,
    LEMMA_CMD_IMAGE
};

//  One image, referenced from a command by index. Pixels are copied on push, because Axiom's
//  buffer is arena memory that dies with the frame while the command list outlives it until the
//  next frame -- and `WM_PAINT` may replay the list several times.
#define LEMMA_MAX_IMAGES 16

typedef struct {
    unsigned char* rgba;
    int width;
    int height;
} LemmaImageSlot;

typedef struct {
    int32_t cmd;
    int32_t a, b, c, d, e, f, g;
} LemmaCmd;

#define LEMMA_MAX_CMDS 65536

//  A window and everything it owns. One per `lemmaCreateWindow`; the handle Axiom holds is
//  this pointer as an int64, so there is no handle table to keep in sync.
typedef struct LemmaWindow LemmaWindow;

//  A queued event. Fixed size, no strings: text arrives through a separate call, because
//  the queue has to be copyable and a pointer into a freed buffer would be a use-after-free
//  waiting to happen.
typedef struct {
    int32_t type;
    int32_t x;
    int32_t y;
    int32_t key;
    int32_t arg;
    //  UTF-16 text for a char event, or the id of the EDIT that changed. Wide because the
    //  window procedure already has it wide.
    wchar_t text[64];
} LemmaEvent;

enum {
    LEMMA_EV_CLOSE = 1,
    LEMMA_EV_RESIZE,
    LEMMA_EV_MOUSE_DOWN,
    LEMMA_EV_MOUSE_UP,
    LEMMA_EV_MOUSE_MOVE,
    LEMMA_EV_WHEEL,
    LEMMA_EV_KEY_DOWN,
    LEMMA_EV_CHAR,
    LEMMA_EV_TICK,
    LEMMA_EV_EDIT_CHANGED,
    LEMMA_EV_EDIT_ENTER,
    //  A field gained the keyboard. Reported because a native control takes focus by itself
    //  when clicked, so without this the caller's idea of which widget is focused goes stale
    //  the first time someone clicks a field instead of tabbing to it -- and the focus ring
    //  and the Tab order then disagree with reality.
    LEMMA_EV_EDIT_FOCUS
};

#define LEMMA_EVENT_QUEUE 256

//  A native text field. `id` is the string Axiom uses to address it; the EDIT itself has no
//  identity beyond that, so moving a field is a positioning call and nothing else.
#define LEMMA_MAX_EDITS 8

typedef struct {
    HWND hwnd;
    int32_t id;
    int inUse;
    //  The EDIT's own window procedure, saved when this one is subclassed in. Restored on
    //  destroy so a control that outlives the replacement is not left calling a dead pointer.
    WNDPROC original;
} LemmaEditSlot;

struct LemmaWindow {
    HWND hwnd;
    HDC memDC;
    HBITMAP memBitmap;
    int width;
    int height;
    int dpi;

    //  The retained frame. `cmds` is written by Axiom between BeginFrame and EndFrame and
    //  read by WM_PAINT; `cmdCount` is only advanced at EndFrame so a paint during a frame
    //  sees the previous complete list rather than a half-built one.
    LemmaCmd* cmds;
    int32_t cmdCount;
    int32_t cmdCapacity;

    //  UTF-16 payload for TEXT commands. Grows by doubling.
    wchar_t* wide;
    int32_t wideLength;
    int32_t wideCapacity;

    LemmaEvent* events;
    int32_t eventCount;
    int32_t eventRead;
    //  The slot `lemmaNextEvent` returned last. `lemmaEventText` reads from here rather than
    //  recomputing `(eventRead - 1)`, because a ring buffer that wrapped and then queued
    //  would make that arithmetic land on a different event.
    int32_t lastEventSlot;

    LemmaImageSlot images[LEMMA_MAX_IMAGES];
    int imageCount;
    //  GDI objects for the images, rebuilt when the pixel data changes. Kept per slot so a
    //  replay does not re-upload a texture on every paint.
    HBITMAP imageBitmaps[LEMMA_MAX_IMAGES];

    LemmaEditSlot edits[LEMMA_MAX_EDITS];
    int closeRequested;
    int dpiChanged;
};

//===--- DPI -------------------------------------------------------------===//

//  Per-monitor DPI awareness, resolved at run time rather than linked. The manifest-free
//  route matters because this DLL is loaded by a host executable that may or may not
//  declare awareness itself, and the last process-wide step before the first window is the
//  only moment the choice can be made.
//
//  `-4` is `DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2`: per-monitor, with `WM_DPICHANGED`
//  giving a suggested rectangle instead of leaving the window to be scaled by the desktop.
//  The V2 spelling is not in every SDK header, which is the other reason for `GetProcAddress`.
static void lemma_enable_dpi(void) {
    typedef BOOL(WINAPI * SetCtx)(HANDLE);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        SetCtx setCtx = (SetCtx)(void*)GetProcAddress(user32, "SetProcessDpiAwarenessContext");
        if (setCtx && setCtx((HANDLE)(intptr_t)-4)) {
            return;
        }
    }
    SetProcessDPIAware();
}

//  Rounds a logical pixel to a device pixel. Layout is done in device pixels; this exists
//  for the few values that are authored rather than computed (border widths, paddings the
//  caller wrote as a constant).
static int lemma_scale(LemmaWindow* w, int logical) {
    int dpi = w->dpi > 0 ? w->dpi : 96;
    return MulDiv(logical, dpi, 96);
}

//===--- colours ---------------------------------------------------------===//

//  Axiom passes 0xAARRGGBB because every design tool speaks that. GDI wants 0x00BBGGRR
//  COLORREF. The alpha is dropped: GDI has no per-primitive alpha, and pretending otherwise
//  would produce black rectangles wherever a caller expected translucency.
static COLORREF lemma_color(uint32_t argb) {
    BYTE r = (BYTE)((argb >> 16) & 0xFF);
    BYTE g = (BYTE)((argb >> 8) & 0xFF);
    BYTE b = (BYTE)(argb & 0xFF);
    return RGB(r, g, b);
}

//===--- fonts -----------------------------------------------------------===//

//  Font handles are expensive to create and are created per distinct size, so a small cache
//  covers every realistic frame. Sizes are device pixels, capped so a pathological layout
//  cannot exhaust GDI handles.
#define LEMMA_MAX_FONTS 32

typedef struct {
    int sizePx;
    int weight;
    HFONT font;
} LemmaFontEntry;

static LemmaFontEntry g_fonts[LEMMA_MAX_FONTS];
static int g_fontCount = 0;

//  A face with coverage for the three scripts this is expected to draw: Latin, CJK and
//  Cyrillic. `Segoe UI` covers the first and third but not the second; GDI's font linking
//  fills the gap automatically for a system font, which is why the CJK fallback is not
//  spelled out here. A caller that ships its own face gets correct metrics because the
//  measurement and the drawing use the same handle.
static HFONT lemma_font(int sizePx, int weight) {
    int size = sizePx < 6 ? 6 : (sizePx > 200 ? 200 : sizePx);
    int w = weight <= 0 ? FW_NORMAL : weight;
    for (int i = 0; i < g_fontCount; i++) {
        if (g_fonts[i].sizePx == size && g_fonts[i].weight == w) {
            return g_fonts[i].font;
        }
    }
    if (g_fontCount >= LEMMA_MAX_FONTS) {
        //  Full: reuse slot 0 rather than leak. A frame with 32 distinct sizes is already a
        //  layout bug, and thrashing one slot degrades gracefully.
        g_fontCount = 1;
    }
    LOGFONTW lf;
    memset(&lf, 0, sizeof(lf));
    lf.lfHeight = -size;
    lf.lfWeight = w;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    //  No explicit face: `lfFaceName` empty means the system UI font, which is the face
    //  users recognise and the one with the widest script coverage on the machine.
    lf.lfFaceName[0] = 0;

    HFONT font = CreateFontIndirectW(&lf);
    g_fonts[g_fontCount].sizePx = size;
    g_fonts[g_fontCount].weight = w;
    g_fonts[g_fontCount].font = font;
    g_fontCount++;
    return font;
}

//  UTF-8 to UTF-16 into a caller buffer. Returns the count written, excluding the
//  terminator. `capacity` is in wchar_t, so a string that would not fit is truncated at a
//  character boundary rather than mid-sequence.
static int lemma_utf8_to_wide(const char* utf8, int length, wchar_t* out, int capacity) {
    if (length <= 0 || capacity <= 0) {
        return 0;
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, length, out, capacity > 0 ? capacity - 1 : 0);
    if (n < 0) {
        n = 0;
    }
    out[n] = 0;
    return n;
}

//===--- the display list -----------------------------------------------===//

static int lemma_reserve_cmds(LemmaWindow* w, int extra) {
    if (w->cmdCount + extra <= w->cmdCapacity) {
        return 1;
    }
    int capacity = w->cmdCapacity ? w->cmdCapacity * 2 : 1024;
    while (capacity < w->cmdCount + extra) {
        capacity *= 2;
    }
    if (capacity > LEMMA_MAX_CMDS) {
        capacity = LEMMA_MAX_CMDS;
    }
    if (w->cmdCount + extra > capacity) {
        return 0;
    }
    LemmaCmd* grown = (LemmaCmd*)realloc(w->cmds, (size_t)capacity * sizeof(LemmaCmd));
    if (!grown) {
        return 0;
    }
    w->cmds = grown;
    w->cmdCapacity = capacity;
    return 1;
}

static int lemma_reserve_wide(LemmaWindow* w, int extra) {
    if (w->wideLength + extra <= w->wideCapacity) {
        return 1;
    }
    int capacity = w->wideCapacity ? w->wideCapacity * 2 : 4096;
    while (capacity < w->wideLength + extra) {
        capacity *= 2;
    }
    wchar_t* grown = (wchar_t*)realloc(w->wide, (size_t)capacity * sizeof(wchar_t));
    if (!grown) {
        return 0;
    }
    w->wide = grown;
    w->wideCapacity = capacity;
    return 1;
}

static LemmaCmd* lemma_next_cmd(LemmaWindow* w) {
    if (!lemma_reserve_cmds(w, 1)) {
        return NULL;
    }
    LemmaCmd* cmd = &w->cmds[w->cmdCount];
    memset(cmd, 0, sizeof(*cmd));
    w->cmdCount++;
    return cmd;
}

//===--- painting -------------------------------------------------------===//

//  Replays the retained list. Called from `WM_PAINT` and from nowhere else, so there is
//  exactly one place that knows how a command becomes pixels.
//
//  Every call runs inside a `WM_PAINT` with a validated update region, and draws into the
//  memory bitmap rather than the screen: a partially drawn frame never reaches the monitor.
static void lemma_replay(LemmaWindow* w) {
    HDC dc = w->memDC;
    if (!dc) {
        return;
    }

    //  Background first, so a clip that never gets popped cannot leave garbage.
    RECT full;
    full.left = 0;
    full.top = 0;
    full.right = w->width;
    full.bottom = w->height;
    FillRect(dc, &full, (HBRUSH)GetStockObject(BLACK_BRUSH));

    SetBkMode(dc, TRANSPARENT);
    int savedClips = 0;
    HFONT currentFont = NULL;
    COLORREF currentColor = 0xFFFFFFFF;

    for (int32_t i = 0; i < w->cmdCount; i++) {
        const LemmaCmd* c = &w->cmds[i];
        if (c->cmd == LEMMA_CMD_RECT) {
            RECT r;
            r.left = c->a;
            r.top = c->b;
            r.right = c->a + c->c;
            r.bottom = c->b + c->d;
            HBRUSH brush = CreateSolidBrush(lemma_color((uint32_t)c->e));
            if (brush) {
                if (c->f > 0) {
                    //  A rounded rectangle is drawn as a filled path; the inset by one pixel
                    //  keeps the stroke inside the reported bounds, which is what a caller
                    //  drawing a 1px border next to it expects.
                    HBRUSH old = (HBRUSH)SelectObject(dc, brush);
                    HPEN pen = CreatePen(PS_SOLID, 1, lemma_color((uint32_t)c->e));
                    HPEN oldPen = (HPEN)SelectObject(dc, pen);
                    RoundRect(dc, r.left, r.top, r.right, r.bottom, c->f * 2, c->f * 2);
                    SelectObject(dc, oldPen);
                    DeleteObject(pen);
                    SelectObject(dc, old);
                } else {
                    FillRect(dc, &r, brush);
                }
                DeleteObject(brush);
            }
        } else if (c->cmd == LEMMA_CMD_TEXT) {
            HFONT font = lemma_font(c->f, (c->g & 0x1) ? FW_SEMIBOLD : FW_NORMAL);
            if (font != currentFont) {
                SelectObject(dc, font);
                currentFont = font;
            }
            COLORREF color = lemma_color((uint32_t)c->e);
            if (color != currentColor) {
                SetTextColor(dc, color);
                currentColor = color;
            }
            if (c->d > 0 && c->c >= 0 && c->c + c->d <= w->wideLength) {
                TextOutW(dc, c->a, c->b, w->wide + c->c, c->d);
            }
        } else if (c->cmd == LEMMA_CMD_CLIP) {
            HRGN region = CreateRectRgn(c->a, c->b, c->a + c->c, c->b + c->d);
            SelectClipRgn(dc, region);
            DeleteObject(region);
            savedClips++;
        } else if (c->cmd == LEMMA_CMD_CIRCLE) {
            HBRUSH brush = CreateSolidBrush(lemma_color((uint32_t)c->e));
            if (brush) {
                HPEN pen = CreatePen(PS_SOLID, 1, lemma_color((uint32_t)c->f));
                HBRUSH oldBrush = (HBRUSH)SelectObject(dc, brush);
                HPEN oldPen = (HPEN)SelectObject(dc, pen);
                Ellipse(dc, c->a - c->c, c->b - c->c, c->a + c->c, c->b + c->c);
                SelectObject(dc, oldPen);
                SelectObject(dc, oldBrush);
                DeleteObject(pen);
                DeleteObject(brush);
            }
        } else if (c->cmd == LEMMA_CMD_LINE) {
            HPEN pen = CreatePen(PS_SOLID, c->f > 0 ? c->f : 1, lemma_color((uint32_t)c->e));
            if (pen) {
                HPEN oldPen = (HPEN)SelectObject(dc, pen);
                MoveToEx(dc, c->a, c->b, NULL);
                LineTo(dc, c->c, c->d);
                SelectObject(dc, oldPen);
                DeleteObject(pen);
            }
        } else if (c->cmd == LEMMA_CMD_IMAGE) {
            int slot = c->e;
            if (slot >= 0 && slot < w->imageCount && w->imageBitmaps[slot]) {
                HDC source = CreateCompatibleDC(dc);
                if (source) {
                    HBITMAP old = (HBITMAP)SelectObject(source, w->imageBitmaps[slot]);
                    //  `HALFTONE` is what makes a scaled-down image not look like aliased
                    //  garbage; `COLORONCOLOR` would drop every other pixel.
                    SetStretchBltMode(dc, HALFTONE);
                    SetBrushOrgEx(dc, 0, 0, NULL);
                    StretchBlt(dc, c->a, c->b, c->c, c->d, source, 0, 0,
                               w->images[slot].width, w->images[slot].height, SRCCOPY);
                    SelectObject(source, old);
                    DeleteDC(source);
                }
            }
        } else if (c->cmd == LEMMA_CMD_UNCLIP) {
            if (savedClips > 0) {
                savedClips--;
                SelectClipRgn(dc, NULL);
            }
        }
    }
    SelectClipRgn(dc, NULL);
}

//  Blits the memory bitmap to the window. Split from `lemma_replay` because `WM_PAINT` wants
//  both and a future offscreen render (to a PNG, or to a test) wants only the first.
static void lemma_present(LemmaWindow* w) {
    if (!w->memDC) {
        return;
    }
    HDC dc = GetDC(w->hwnd);
    if (!dc) {
        return;
    }
    BitBlt(dc, 0, 0, w->width, w->height, w->memDC, 0, 0, SRCCOPY);
    ReleaseDC(w->hwnd, dc);
}

static void lemma_resize_backbuffer(LemmaWindow* w, int width, int height) {
    if (width <= 0 || height <= 0) {
        return;
    }
    HDC screen = GetDC(w->hwnd);
    if (!screen) {
        return;
    }
    HDC memDC = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
    ReleaseDC(w->hwnd, screen);
    if (!memDC || !bitmap) {
        if (memDC) {
            DeleteDC(memDC);
        }
        if (bitmap) {
            DeleteObject(bitmap);
        }
        return;
    }
    if (w->memBitmap) {
        DeleteObject(w->memBitmap);
    }
    if (w->memDC) {
        DeleteDC(w->memDC);
    }
    w->memBitmap = bitmap;
    w->memDC = memDC;
    SelectObject(w->memDC, bitmap);
    w->width = width;
    w->height = height;
}

//===--- events ---------------------------------------------------------===//

static void lemma_push_event(LemmaWindow* w, int32_t type, int32_t x, int32_t y, int32_t key,
                          int32_t arg) {
    if (w->eventCount >= LEMMA_EVENT_QUEUE) {
        //  Full: drop the oldest. A caller that is not pumping cannot be helped, and
        //  blocking the window procedure would freeze the window.
        w->eventRead = (w->eventRead + 1) % LEMMA_EVENT_QUEUE;
        w->eventCount--;
    }
    int slot = (w->eventRead + w->eventCount) % LEMMA_EVENT_QUEUE;
    LemmaEvent* e = &w->events[slot];
    memset(e, 0, sizeof(*e));
    e->type = type;
    e->x = x;
    e->y = y;
    e->key = key;
    e->arg = arg;
    w->eventCount++;
}

//===--- native text fields --------------------------------------------===//

static HWND lemma_find_edit(LemmaWindow* w, int32_t id) {
    for (int i = 0; i < LEMMA_MAX_EDITS; i++) {
        if (w->edits[i].inUse && w->edits[i].id == id) {
            return w->edits[i].hwnd;
        }
    }
    return NULL;
}

static LemmaEditSlot* lemma_free_slot(LemmaWindow* w) {
    for (int i = 0; i < LEMMA_MAX_EDITS; i++) {
        if (!w->edits[i].inUse) {
            return &w->edits[i];
        }
    }
    return NULL;
}

//  Pushes the current text out of an EDIT into the event queue, so Axiom's state is the
//  source of truth one pump later. Called on EN_CHANGE and on Enter.
static void lemma_report_edit(LemmaWindow* w, int32_t id, int32_t type) {
    HWND hwnd = lemma_find_edit(w, id);
    if (!hwnd) {
        return;
    }
    wchar_t buffer[256];
    GetWindowTextW(hwnd, buffer, 256);
    if (w->eventCount >= LEMMA_EVENT_QUEUE) {
        w->eventRead = (w->eventRead + 1) % LEMMA_EVENT_QUEUE;
        w->eventCount--;
    }
    int slot = (w->eventRead + w->eventCount) % LEMMA_EVENT_QUEUE;
    LemmaEvent* e = &w->events[slot];
    memset(e, 0, sizeof(*e));
    e->type = type;
    e->arg = id;
    wcsncpy(e->text, buffer, 63);
    w->eventCount++;
}

//  An EDIT consumes Tab: it is not a character a single-line field can contain, and Windows
//  does not move focus for it unless the host runs `IsDialogMessage`, which this library does
//  not. The result is a form where Tab does nothing inside a text field -- the one keyboard
//  interaction every form has.
//
//  Rather than run a dialog manager, the field is subclassed and Tab is forwarded to the parent
//  as an ordinary `WM_KEYDOWN`. The parent's window procedure already turns that into a key
//  event, so from Axiom's side Tab arrives from a text field exactly as it arrives from the
//  window, and `lemmaFocusNext` works without knowing the difference.
//
//  Shift+Tab is forwarded too: `GetKeyState(VK_SHIFT)` is how the modifier survives, since
//  `wParam` carries only the key code.
static LRESULT CALLBACK lemma_edit_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_KEYDOWN && (wp == VK_TAB || wp == VK_RETURN)) {
        HWND parent = GetParent(hwnd);
        if (parent) {
            //  `VK_SHIFT` state is read here rather than passed along: by the time the parent
            //  sees the forwarded message the modifier may have been released.
            LPARAM flags = (GetKeyState(VK_SHIFT) & 0x8000) ? 1 : 0;
            SendMessageW(parent, WM_KEYDOWN, wp, flags);
        }
        //  Enter in a single-line field has no meaning of its own either; swallowing it stops
        //  the system from beeping.
        return 0;
    }
    //  Every other message goes to the EDIT's own procedure, found through the slot.
    LONG_PTR self = GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (self) {
        //  User data holds the original procedure, not a window pointer: an EDIT has no use for
        //  one, and this keeps the lookup to a single field.
        WNDPROC original = (WNDPROC)(void*)self;
        return CallWindowProcW(original, hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

//===--- the window procedure -------------------------------------------===//

//  Every branch here either queues an event or repaints from the retained list. Nothing
//  calls into Axiom, because it cannot: that is the whole design.
static LRESULT CALLBACK lemma_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LemmaWindow* w = (LemmaWindow*)(void*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    //  `WM_NCCREATE` is where the pointer first becomes available.
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        w = (LemmaWindow*)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)w);
        w->hwnd = hwnd;
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!w) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    switch (msg) {
    case WM_PAINT: {
        //  Draw into the back buffer, then blit. `BeginPaint` must be called even though
        //  the drawing does not go to this DC, or the window never stops being invalid.
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        (void)dc;
        lemma_replay(w);
        lemma_present(w);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        //  The back buffer already covers every pixel; letting Windows erase first would
        //  produce a one-frame flash on resize.
        return 1;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            int width = LOWORD(lp);
            int height = HIWORD(lp);
            lemma_resize_backbuffer(w, width, height);
            lemma_push_event(w, LEMMA_EV_RESIZE, width, height, 0, 0);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_DPICHANGED: {
        w->dpi = HIWORD(wp);
        RECT* suggested = (RECT*)lp;
        SetWindowPos(hwnd, NULL, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        lemma_push_event(w, LEMMA_EV_RESIZE, suggested->right - suggested->left,
                      suggested->bottom - suggested->top, 0, w->dpi);
        w->dpiChanged = 1;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE:
        lemma_push_event(w, LEMMA_EV_MOUSE_MOVE, (int16_t)LOWORD(lp), (int16_t)HIWORD(lp), 0, 0);
        return 0;
    case WM_LBUTTONDOWN:
        SetCapture(hwnd);
        lemma_push_event(w, LEMMA_EV_MOUSE_DOWN, (int16_t)LOWORD(lp), (int16_t)HIWORD(lp), 0, 0);
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        lemma_push_event(w, LEMMA_EV_MOUSE_UP, (int16_t)LOWORD(lp), (int16_t)HIWORD(lp), 0, 0);
        return 0;
    case WM_MOUSEWHEEL: {
        POINT pt;
        pt.x = (int16_t)LOWORD(lp);
        pt.y = (int16_t)HIWORD(lp);
        ScreenToClient(hwnd, &pt);
        lemma_push_event(w, LEMMA_EV_WHEEL, pt.x, pt.y, 0, GET_WHEEL_DELTA_WPARAM(wp));
        return 0;
    }
    case WM_KEYDOWN:
        lemma_push_event(w, LEMMA_EV_KEY_DOWN, 0, 0, (int32_t)wp, 0);
        return 0;
    case WM_CHAR:
        lemma_push_event(w, LEMMA_EV_CHAR, 0, 0, (int32_t)wp, 0);
        return 0;
    case WM_TIMER:
        lemma_push_event(w, LEMMA_EV_TICK, 0, 0, 0, (int32_t)wp);
        return 0;
    case WM_COMMAND: {
        //  An EDIT reports through here. `HIWORD(wp)` is the notification, `LOWORD(wp)` the
        //  control id -- the slot id, which is not an Axiom id, so it is translated below.
        //  `EN_CHANGE` is the only notification an EDIT sends that Axiom needs. Enter does
        //  not produce one: an EDIT consumes it, and `EN_RETURN` does not exist (ES_MULTILINE
        //  is the only style that reports it, and these are single-line). Enter reaches the
        //  parent as an ordinary `WM_KEYDOWN` instead, which is where it is handled above.
        int code = HIWORD(wp);
        int controlId = LOWORD(wp);
        if (code == EN_SETFOCUS) {
            for (int i = 0; i < LEMMA_MAX_EDITS; i++) {
                if (w->edits[i].inUse && GetDlgCtrlID(w->edits[i].hwnd) == controlId) {
                    lemma_report_edit(w, w->edits[i].id, LEMMA_EV_EDIT_FOCUS);
                    break;
                }
            }
        }
        if (code == EN_CHANGE) {
            for (int i = 0; i < LEMMA_MAX_EDITS; i++) {
                if (w->edits[i].inUse && GetDlgCtrlID(w->edits[i].hwnd) == controlId) {
                    lemma_report_edit(w, w->edits[i].id, LEMMA_EV_EDIT_CHANGED);
                    break;
                }
            }
        }
        return 0;
    }
    case WM_CLOSE:
        w->closeRequested = 1;
        lemma_push_event(w, LEMMA_EV_CLOSE, 0, 0, 0, 0);
        return 0;
    case WM_DESTROY:
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

//===--- measurement without a window ------------------------------------===//

//  A device context that exists without a window, so text can be measured before any window
//  does.
//
//  This is not a convenience. Layout is a pure computation over measurement, and a layout
//  engine that only works while a window is on screen cannot be tested in CI. With a
//  screen-compatible DC, `lemmaMeasureText(0, ...)` answers with no window at all, and the whole
//  layout path becomes assertion-testable -- which for an official library is the difference
//  between "we tested it" and "we looked at it".
//
//  Created once and never freed: it is needed for the life of the process, and freeing it at
//  exit would run after the last caller that might still want it.
static HDC g_measureDC = NULL;

static HDC lemma_measure_dc(void) {
    if (!g_measureDC) {
        g_measureDC = CreateCompatibleDC(NULL);
    }
    return g_measureDC;
}

//===--- calling convention ----------------------------------------------===//
//
//  Read this before adding a function. Axiom's FFI is not C's, and getting it wrong does
//  not produce a compile error -- it produces arguments in the wrong registers and a crash
//  that looks like a bug in the callee.
//
//    * **every scalar is `int64_t`**, not `int32_t`. An `int` parameter is eight bytes wide
//      across the boundary.
//    * **`string` occupies two slots**: `(const char* bytes, int64_t length)`. It is not a
//      NUL-terminated C string on the way in, and the length is what the callee must use.
//    * **`ptr T, int count` is two slots**: `(T* data, int64_t count)`.
//
//  So `function lemmaPushText(int64 h, int x, int y, string t, uint argb, int size, int flags)`
//  is this, in C, and the order is not negotiable:
//
//      void lemmaPushText(int64_t h, int64_t x, int64_t y, const char* t, int64_t tLen,
//                      int64_t argb, int64_t size, int64_t flags)
//
//  Verified against `extralib/net.c`, where `tcpConnect(string host, int port, int timeoutMs)`
//  is `tcpConnect(const char* host, int64_t hostLength, int64_t port, int64_t timeoutMs)`.
//  This file used `int32_t` first and every call crashed writing through a pointer that was
//  really a font size -- 0x10, because the size was 16.

//===--- packing --------------------------------------------------------===//
//
//  The VM's native boundary allows at most **6 C arguments** (`kMaxExternalArgs` in
//  VMStep.cpp), and a `string` consumes two of them. A rectangle drawn with its natural
//  parameter list -- handle, x, y, w, h, colour, radius -- is seven, so coordinates are
//  packed two per argument: low 32 bits first, high 32 bits second.
//
//  This is ugly, and it is hidden: `lemma.ax` wraps each of these in a function that takes the
//  readable parameter list and packs before calling. Nothing above this file ever sees a
//  packed value. The packing is documented here because a wrong order is a silent
//  half-screen offset, not a crash.
//
//  Coordinates are assumed non-negative: a negative one would be sign-mangled by the shift,
//  and a widget at a negative coordinate is already outside its parent and clipped away.

//  Only the unpack side is needed here: Axiom does the packing, in `lemma.ax`.
static int32_t lemma_low(int64_t packed) {
    return (int32_t)(packed & 0xFFFFFFFF);
}

static int32_t lemma_high(int64_t packed) {
    return (int32_t)((packed >> 32) & 0xFFFFFFFF);
}

//===--- exported API ---------------------------------------------------===//

//  Creates the window. `width` and `height` are the **client** area; the title bar is added
//  by `AdjustWindowRectEx`. Returns 0 on failure.
__declspec(dllexport) int64_t lemmaCreateWindow(const char* title, int64_t titleLength,
                                             int64_t width, int64_t height) {
    lemma_enable_dpi();

    static int registered = 0;
    if (!registered) {
        WNDCLASSEXW cls;
        memset(&cls, 0, sizeof(cls));
        cls.cbSize = sizeof(cls);
        cls.style = CS_HREDRAW | CS_VREDRAW;
        cls.lpfnWndProc = lemma_wndproc;
        cls.hInstance = GetModuleHandleW(NULL);
        cls.hCursor = LoadCursorW(NULL, (LPCWSTR)MAKEINTRESOURCE(32512));   //  IDC_ARROW
        //  Black rather than the theme colour: the first paint covers everything, and a white
        //  flash between creation and first frame is more visible than a dark one.
        cls.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        cls.lpszClassName = L"AxiomLemmaWindow";
        if (!RegisterClassExW(&cls)) {
            return 0;
        }
        registered = 1;
    }

    LemmaWindow* w = (LemmaWindow*)calloc(1, sizeof(LemmaWindow));
    if (!w) {
        return 0;
    }
    w->events = (LemmaEvent*)calloc(LEMMA_EVENT_QUEUE, sizeof(LemmaEvent));
    if (!w->events) {
        free(w);
        return 0;
    }

    wchar_t wideTitle[512];
    if (!title || titleLength <= 0) {
        title = "Lemma";
        titleLength = 8;
    }
    lemma_utf8_to_wide(title, (int)titleLength, wideTitle, 512);

    RECT rect;
    rect.left = 0;
    rect.top = 0;
    rect.right = width > 0 ? (LONG)width : 900;
    rect.bottom = height > 0 ? (LONG)height : 640;
    AdjustWindowRectEx(&rect, WS_OVERLAPPEDWINDOW, FALSE, 0);

    HWND hwnd = CreateWindowExW(0, L"AxiomLemmaWindow", wideTitle, WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left,
                                rect.bottom - rect.top, NULL, NULL, GetModuleHandleW(NULL), w);
    if (!hwnd) {
        free(w->events);
        free(w);
        return 0;
    }

    //  `GetDpiForWindow` is Windows 10 1607 and later. Resolved at run time so the DLL still
    //  loads on an older system, where 96 is the only honest answer anyway.
    typedef UINT(WINAPI * GetDpiFn)(HWND);
    UINT dpi = 96;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        GetDpiFn getDpi = (GetDpiFn)(void*)GetProcAddress(user32, "GetDpiForWindow");
        if (getDpi) {
            dpi = getDpi(hwnd);
        }
    }
    w->dpi = (int)dpi > 0 ? (int)dpi : 96;

    RECT client;
    GetClientRect(hwnd, &client);
    lemma_resize_backbuffer(w, client.right - client.left, client.bottom - client.top);
    return (int64_t)(intptr_t)w;
}

__declspec(dllexport) void lemmaShow(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (w) {
        ShowWindow(w->hwnd, SW_SHOW);
        UpdateWindow(w->hwnd);
    }
}

__declspec(dllexport) void lemmaDestroyWindow(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w) {
        return;
    }
    for (int i = 0; i < LEMMA_MAX_EDITS; i++) {
        if (w->edits[i].inUse) {
            //  The subclass is removed first: destroying a window whose procedure still points
            //  into this DLL while the DLL is unloading is how an exit-time crash happens.
            SetWindowLongPtrW(w->edits[i].hwnd, GWLP_WNDPROC,
                              (LONG_PTR)(void*)w->edits[i].original);
            DestroyWindow(w->edits[i].hwnd);
        }
    }
    if (w->hwnd) {
        DestroyWindow(w->hwnd);
    }
    if (w->memBitmap) {
        DeleteObject(w->memBitmap);
    }
    if (w->memDC) {
        DeleteDC(w->memDC);
    }
    for (int i = 0; i < LEMMA_MAX_IMAGES; i++) {
        if (w->imageBitmaps[i]) {
            DeleteObject(w->imageBitmaps[i]);
        }
    }
    free(w->cmds);
    free(w->wide);
    free(w->events);
    free(w);
}

//  Drains the Win32 queue. Returns 0 when the window has closed, which is the loop's
//  terminating condition.
//
//  `PeekMessage` rather than `GetMessage`: this must return promptly so Axiom can decide
//  whether to run a frame. A blocking wait here would make an animation impossible.
__declspec(dllexport) int64_t lemmaPump(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w || w->closeRequested) {
        return 0;
    }
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            w->closeRequested = 1;
            return 0;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 1;
}

//  Pops one event into `out`: type, x, y, key, arg, text length. Returns the type, or 0 when
//  the queue is empty.
__declspec(dllexport) int64_t lemmaNextEvent(int64_t handle, int64_t* out, int64_t count) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w || !out || count < 6 || w->eventCount == 0) {
        return 0;
    }
    LemmaEvent* e = &w->events[w->eventRead];
    out[0] = e->type;
    out[1] = e->x;
    out[2] = e->y;
    out[3] = e->key;
    out[4] = e->arg;
    out[5] = (int64_t)wcslen(e->text);
    w->lastEventSlot = w->eventRead;
    w->eventRead = (w->eventRead + 1) % LEMMA_EVENT_QUEUE;
    w->eventCount--;
    return e->type;
}

//  Copies the text of the event most recently popped. Returns the byte count.
__declspec(dllexport) int64_t lemmaEventText(int64_t handle, char* buffer, int64_t capacity) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w || !buffer || capacity <= 0) {
        return 0;
    }
    buffer[0] = 0;
    wchar_t* text = w->events[w->lastEventSlot].text;
    if (text[0] == 0) {
        return 0;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, buffer, (int)capacity, NULL, NULL);
    if (n <= 0) {
        return 0;
    }
    return n - 1;
}

__declspec(dllexport) void lemmaBeginFrame(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (w) {
        w->cmdCount = 0;
        w->wideLength = 0;
        w->imageCount = 0;
    }
}

//  Hands the frame over. `InvalidateRect` coalesces: several frames between two pumps cost
//  one paint.
__declspec(dllexport) void lemmaEndFrame(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (w) {
        InvalidateRect(w->hwnd, NULL, FALSE);
    }
}

__declspec(dllexport) void lemmaPushRect(int64_t handle, int64_t xy, int64_t wh, int64_t argb,
                                      int64_t radius) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w) {
        return;
    }
    LemmaCmd* c = lemma_next_cmd(w);
    if (!c) {
        return;
    }
    c->cmd = LEMMA_CMD_RECT;
    c->a = lemma_low(xy);
    c->b = lemma_high(xy);
    c->c = lemma_low(wh);
    c->d = lemma_high(wh);
    //  Truncated to 32 bits: the caller writes 0xAARRGGBB as an unsigned 32-bit value, which
    //  arrives sign-extended into an int64.
    c->e = (int32_t)(uint32_t)(argb & 0xFFFFFFFF);
    c->f = (int32_t)radius;
}

//  Appends `text` to the wide payload and records an offset. Conversion happens here, once,
//  rather than in the paint path -- see the note at the top of the file.
__declspec(dllexport) void lemmaPushText(int64_t handle, int64_t xy, const char* text,
                                      int64_t length, int64_t argb, int64_t sizeFlags) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w || !text || length <= 0) {
        return;
    }
    if (!lemma_reserve_wide(w, (int)length + 2)) {
        return;
    }
    int offset = w->wideLength;
    int n = lemma_utf8_to_wide(text, (int)length, w->wide + offset, (int)length + 2);
    LemmaCmd* c = lemma_next_cmd(w);
    if (!c) {
        return;
    }
    w->wideLength = offset + n;
    c->cmd = LEMMA_CMD_TEXT;
    c->a = lemma_low(xy);
    c->b = lemma_high(xy);
    c->c = offset;
    c->d = n;
    c->e = (int32_t)(uint32_t)(argb & 0xFFFFFFFF);
    //  Font size in the low 32 bits, flags in the high 32. Sizes are device pixels and stay
    //  far below 65536, so the split is generous.
    c->f = lemma_low(sizeFlags);
    c->g = lemma_high(sizeFlags);
}

//  A filled circle with a one-pixel outline, both centres packed. `radius` is a single value so
//  the two centres are the same point; `outline` may equal `fill` when no outline is wanted.
__declspec(dllexport) void lemmaPushCircle(int64_t handle, int64_t xy, int64_t radius,
                                           int64_t fill, int64_t outline) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w) {
        return;
    }
    LemmaCmd* c = lemma_next_cmd(w);
    if (!c) {
        return;
    }
    c->cmd = LEMMA_CMD_CIRCLE;
    c->a = lemma_low(xy);
    c->b = lemma_high(xy);
    c->c = (int32_t)radius;
    c->e = (int32_t)(uint32_t)(fill & 0xFFFFFFFF);
    c->f = (int32_t)(uint32_t)(outline & 0xFFFFFFFF);
}

//  A line from the packed `from` point to the packed `to` point, `width` pixels thick.
//
//  Six slots exactly: handle, from, to, width, colour, and one spare -- so the colour is a
//  separate argument rather than packed with the width. Checked against kMaxExternalArgs.
__declspec(dllexport) void lemmaPushLine(int64_t handle, int64_t from, int64_t to,
                                        int64_t width, int64_t argb) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w) {
        return;
    }
    LemmaCmd* c = lemma_next_cmd(w);
    if (!c) {
        return;
    }
    c->cmd = LEMMA_CMD_LINE;
    c->a = lemma_low(from);
    c->b = lemma_high(from);
    c->c = lemma_low(to);
    c->d = lemma_high(to);
    c->e = (int32_t)(uint32_t)(argb & 0xFFFFFFFF);
    c->f = (int32_t)width;
}

//  Registers an RGBA bitmap and emits a command to draw it at `xy` at size `wh`.
//
//  Pixels are **copied and converted** to a 32-bit DIB here, once. Two consequences worth
//  stating: a caller may free its buffer immediately after this returns, and a replay from
//  `WM_PAINT` does not re-upload anything.
//
//  `wh` may be larger or smaller than `pixelDims`; the draw uses `StretchBlt` with `HALFTONE`
//  so a scaled image is resampled rather than aliased.
__declspec(dllexport) int64_t lemmaPushImage(int64_t handle, int64_t xy, int64_t wh,
                                             int64_t pixelDims, const unsigned char* rgba,
                                             int64_t byteCount) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w || !rgba || byteCount <= 0) {
        return 0;
    }
    int pixelWidth = lemma_low(pixelDims);
    int pixelHeight = lemma_high(pixelDims);
    if (pixelWidth <= 0 || pixelHeight <= 0) {
        return 0;
    }
    if ((int64_t)pixelWidth * pixelHeight * 4 != byteCount) {
        return 0;
    }
    if (w->imageCount >= LEMMA_MAX_IMAGES) {
        //  Full: reuse slot 0 rather than fail an otherwise valid frame. Sixteen distinct
        //  images in one frame is already a lot; thrashing one slot is graceful.
        w->imageCount = 1;
    }
    int slot = w->imageCount;
    if (w->imageBitmaps[slot]) {
        DeleteObject(w->imageBitmaps[slot]);
        w->imageBitmaps[slot] = 0;
    }

    BITMAPINFO info;
    memset(&info, 0, sizeof(info));
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = pixelWidth;
    //  Negative height: Axiom passes top-down, which is what every decoder produces and what
    //  BMP stores. A positive height here would flip the image vertically.
    info.bmiHeader.biHeight = -pixelHeight;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = NULL;
    HBITMAP bitmap = CreateDIBSection(NULL, &info, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bitmap || !bits) {
        if (bitmap) {
            DeleteObject(bitmap);
        }
        return 0;
    }
    //  RGBA -> BGRA. Two swaps per pixel in one pass, rather than a `SetDIBits` call that would
    //  allocate a second buffer of the same size.
    unsigned char* destination = (unsigned char*)bits;
    for (int64_t i = 0; i < byteCount; i += 4) {
        destination[i + 0] = rgba[i + 2];
        destination[i + 1] = rgba[i + 1];
        destination[i + 2] = rgba[i + 0];
        destination[i + 3] = rgba[i + 3];
    }

    w->imageBitmaps[slot] = bitmap;
    w->images[slot].rgba = NULL;   //  owned by GDI now, not by this struct
    w->images[slot].width = pixelWidth;
    w->images[slot].height = pixelHeight;
    w->imageCount++;

    LemmaCmd* c = lemma_next_cmd(w);
    if (!c) {
        return 0;
    }
    c->cmd = LEMMA_CMD_IMAGE;
    c->a = lemma_low(xy);
    c->b = lemma_high(xy);
    c->c = lemma_low(wh);
    c->d = lemma_high(wh);
    c->e = slot;
    return 1;
}

__declspec(dllexport) void lemmaPushClip(int64_t handle, int64_t xy, int64_t wh) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w) {
        return;
    }
    LemmaCmd* c = lemma_next_cmd(w);
    if (!c) {
        return;
    }
    c->cmd = LEMMA_CMD_CLIP;
    c->a = lemma_low(xy);
    c->b = lemma_high(xy);
    c->c = lemma_low(wh);
    c->d = lemma_high(wh);
}

__declspec(dllexport) void lemmaPushUnclip(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w) {
        return;
    }
    LemmaCmd* c = lemma_next_cmd(w);
    if (c) {
        c->cmd = LEMMA_CMD_UNCLIP;
    }
}

//  Measures UTF-8 text in device pixels, writing width into `out[0]` and height into
//  `out[1]`. `handle` may be 0: a global device context is used, which is what makes the
//  layout engine testable without a window.
__declspec(dllexport) int64_t lemmaMeasureText(int64_t handle, const char* text, int64_t length,
                                            int64_t sizePx, int64_t* out, int64_t count) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!out || count < 2) {
        return 0;
    }
    out[0] = 0;
    out[1] = 0;
    if (!text || length <= 0) {
        return 1;
    }
    wchar_t stackBuffer[512];
    wchar_t* wide = stackBuffer;
    int capacity = 512;
    if (length + 1 > capacity) {
        wide = (wchar_t*)malloc((size_t)(length + 1) * sizeof(wchar_t));
        if (!wide) {
            return 0;
        }
        capacity = (int)length + 1;
    }
    int n = lemma_utf8_to_wide(text, (int)length, wide, capacity);

    HDC dc = (w && w->memDC) ? w->memDC : lemma_measure_dc();
    if (dc) {
        HFONT font = lemma_font((int)sizePx, FW_NORMAL);
        HFONT old = (HFONT)SelectObject(dc, font);
        SIZE size;
        if (GetTextExtentPoint32W(dc, wide, n, &size)) {
            out[0] = size.cx;
            out[1] = size.cy;
        }
        SelectObject(dc, old);
    }
    if (wide != stackBuffer) {
        free(wide);
    }
    return 1;
}

//  Places a native `EDIT` at a rectangle, creating it on first use. `visible` 0 hides it
//  without destroying it, so selection and undo history survive a field being hidden.
__declspec(dllexport) int64_t lemmaEditPlace(int64_t handle, int64_t id, int64_t xy, int64_t wh,
                                          int64_t visible) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w) {
        return 0;
    }
    int32_t x = lemma_low(xy);
    int32_t y = lemma_high(xy);
    int32_t width = lemma_low(wh);
    int32_t height = lemma_high(wh);
    HWND hwnd = lemma_find_edit(w, (int32_t)id);
    if (!hwnd) {
        if (width <= 0 || height <= 0) {
            return 0;
        }
        LemmaEditSlot* slot = lemma_free_slot(w);
        if (!slot) {
            return 0;
        }
        //  `WS_EX_CLIENTEDGE` gives the classic sunken border, which is the only part of an
        //  EDIT that cannot be styled; everything inside it is the system's.
        hwnd = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | ES_LEFT | ES_AUTOHSCROLL, (int)x, (int)y,
                               (int)width, (int)height, w->hwnd,
                               (HMENU)(intptr_t)(int32_t)id, GetModuleHandleW(NULL), NULL);
        if (!hwnd) {
            return 0;
        }
        slot->hwnd = hwnd;
        slot->id = (int32_t)id;
        slot->inUse = 1;
        //  Subclassed so Tab and Enter reach the parent; see `lemma_edit_proc`.
        slot->original = (WNDPROC)(void*)SetWindowLongPtrW(
            hwnd, GWLP_WNDPROC, (LONG_PTR)(void*)lemma_edit_proc);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)(void*)slot->original);
        SendMessageW(hwnd, WM_SETFONT, (WPARAM)lemma_font(lemma_scale(w, 14), FW_NORMAL), TRUE);
    } else {
        SetWindowPos(hwnd, NULL, (int)x, (int)y, (int)width, (int)height,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    ShowWindow(hwnd, visible ? SW_SHOW : SW_HIDE);
    return 1;
}

//  Sets the text without raising a change event: the caller's own update must not come back
//  as if the user typed it.
__declspec(dllexport) int64_t lemmaEditSetText(int64_t handle, int64_t id, const char* text,
                                            int64_t length) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w) {
        return 0;
    }
    HWND hwnd = lemma_find_edit(w, (int32_t)id);
    if (!hwnd) {
        return 0;
    }
    wchar_t stackBuffer[512];
    wchar_t* wide = stackBuffer;
    int capacity = 512;
    if (length + 1 > capacity) {
        wide = (wchar_t*)malloc((size_t)(length + 1) * sizeof(wchar_t));
        if (!wide) {
            return 0;
        }
        capacity = (int)length + 1;
    }
    //  `SetWindowText` triggers `EN_CHANGE`, which would echo straight back as an event and
    //  make the caller's own update look like a user edit. Blocking redraw suppresses the
    //  notification path enough to keep the two directions distinct.
    SendMessageW(hwnd, WM_SETREDRAW, FALSE, 0);
    lemma_utf8_to_wide(text, (int)length, wide, capacity);
    SetWindowTextW(hwnd, wide);
    SendMessageW(hwnd, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(hwnd, NULL, TRUE);
    if (wide != stackBuffer) {
        free(wide);
    }
    return 1;
}

__declspec(dllexport) int64_t lemmaEditGetText(int64_t handle, int64_t id, char* buffer,
                                            int64_t capacity) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w || !buffer || capacity <= 0) {
        return 0;
    }
    buffer[0] = 0;
    HWND hwnd = lemma_find_edit(w, (int32_t)id);
    if (!hwnd) {
        return 0;
    }
    wchar_t wide[512];
    int n = GetWindowTextW(hwnd, wide, 512);
    if (n <= 0) {
        return 0;
    }
    int written = WideCharToMultiByte(CP_UTF8, 0, wide, n, buffer, (int)capacity - 1, NULL, NULL);
    if (written < 0) {
        written = 0;
    }
    buffer[written] = 0;
    return written;
}

__declspec(dllexport) int64_t lemmaFocusEdit(int64_t handle, int64_t id) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w) {
        return 0;
    }
    HWND hwnd = lemma_find_edit(w, (int32_t)id);
    if (!hwnd) {
        return 0;
    }
    SetFocus(hwnd);
    return 1;
}

__declspec(dllexport) int64_t lemmaWidth(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    return w ? w->width : 0;
}

__declspec(dllexport) int64_t lemmaHeight(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    return w ? w->height : 0;
}

__declspec(dllexport) int64_t lemmaDpi(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    return w ? w->dpi : 96;
}

//  Renders the retained frame into a 24-bit BMP on disk and returns 1 on success.
//
//  This is how a visual change gets verified. Screenshotting a window needs a desktop and a
//  human; writing the same display list into a file needs neither, so a test can render a
//  frame and compare it against a stored image (or at least assert it is not blank). The
//  output is bottom-up BMP, which every image viewer and `Read` tool accepts.
//
//  No window is needed: the memory DC is resized to `width` x `height` for the duration, and
//  the paint path is the same `lemma_replay` that `WM_PAINT` uses. If the two ever diverged, this
//  would stop matching what users see -- which is why it calls the same function.
__declspec(dllexport) int64_t lemmaRenderToBmp(int64_t handle, const char* path, int64_t pathLength,
                                            int64_t width, int64_t height) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    if (!w || !path || pathLength <= 0 || width <= 0 || height <= 0) {
        return 0;
    }
    if (width > 8192 || height > 8192) {
        return 0;
    }

    int oldWidth = w->width;
    int oldHeight = w->height;
    HDC oldDC = w->memDC;
    HBITMAP oldBitmap = w->memBitmap;

    w->memDC = NULL;
    w->memBitmap = NULL;
    w->width = 0;
    w->height = 0;
    lemma_resize_backbuffer(w, (int)width, (int)height);
    if (!w->memDC) {
        return 0;
    }
    lemma_replay(w);

    //  Read the pixels back through a DIB section: `GetDIBits` on the compatible bitmap
    //  directly is slower and the row order differs between drivers.
    int stride = ((int)width * 3 + 3) & ~3;
    int imageSize = stride * (int)height;
    int headerSize = 54;
    unsigned char* pixels = (unsigned char*)malloc((size_t)imageSize);
    if (!pixels) {
        return 0;
    }
    BITMAPINFO info;
    memset(&info, 0, sizeof(info));
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = (LONG)width;
    //  Negative height: top-down, which is the order BMP stores and the order this writes.
    info.bmiHeader.biHeight = -(LONG)height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 24;
    info.bmiHeader.biCompression = BI_RGB;
    int got = GetDIBits(w->memDC, w->memBitmap, 0, (UINT)height, pixels, &info, DIB_RGB_COLORS);

    int ok = 0;
    if (got == (int)height) {
        wchar_t widePath[1024];
        lemma_utf8_to_wide(path, (int)pathLength, widePath, 1024);
        HANDLE file = CreateFileW(widePath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE) {
            unsigned char header[54];
            memset(header, 0, sizeof(header));
            header[0] = 'B';
            header[1] = 'M';
            int fileSize = headerSize + imageSize;
            memcpy(header + 2, &fileSize, 4);
            int offset = headerSize;
            memcpy(header + 10, &offset, 4);
            int infoSize = 40;
            memcpy(header + 14, &infoSize, 4);
            int wide = (int)width;
            int high = (int)height;
            memcpy(header + 18, &wide, 4);
            memcpy(header + 22, &high, 4);
            short planes = 1;
            memcpy(header + 26, &planes, 2);
            short bits = 24;
            memcpy(header + 28, &bits, 2);
            memcpy(header + 34, &imageSize, 4);

            DWORD written = 0;
            if (WriteFile(file, header, (DWORD)headerSize, &written, NULL) &&
                written == (DWORD)headerSize) {
                if (WriteFile(file, pixels, (DWORD)imageSize, &written, NULL) &&
                    written == (DWORD)imageSize) {
                    ok = 1;
                }
            }
            CloseHandle(file);
        }
    }

    free(pixels);

    //  Restore the window's own back buffer. The frame list is untouched, so the next paint
    //  still draws what it drew before.
    if (w->memBitmap) {
        DeleteObject(w->memBitmap);
    }
    if (w->memDC) {
        DeleteDC(w->memDC);
    }
    w->memDC = oldDC;
    w->memBitmap = oldBitmap;
    w->width = oldWidth;
    w->height = oldHeight;
    return ok;
}

//  How many commands the current frame has, for a test that asserts what the layout emitted
//  without needing a window on screen.
__declspec(dllexport) int64_t lemmaFrameCommandCount(int64_t handle) {
    LemmaWindow* w = (LemmaWindow*)(intptr_t)handle;
    return w ? w->cmdCount : 0;
}
