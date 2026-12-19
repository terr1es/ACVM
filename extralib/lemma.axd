//  lemma.axd — the native window, the message pump, and GDI drawing.
//
//  `library "lemma"` means these functions live in lemma.dll (Windows) / lemma.so.
//
//      function import (return:(lemma));    // resolves to lemma.axd + lemma.ax
//
//  ── the shape of the API is not a preference ──────────────────────────────
//
//  Axiom has no function pointer type and the C side cannot receive an Axiom function, so
//  Windows cannot call your code at all. A Win32 window normally works the other way round:
//  the OS calls a `WNDPROC` you supply. What is possible is the inverse, and it is what this
//  header declares:
//
//      while (lemmaPump(win)) {                  // drain the OS queue
//          while (lemmaNextEvent(...)) { apply }  // the only place state changes
//          lemmaBeginFrame(win);
//          ... push rects and text ...
//          lemmaEndFrame(win);                    // hand it over, get a repaint
//      }
//
//  ── why `lemmaEndFrame` and not "draw now" ───────────────────────────────────
//
//  The frame is **retained on the C side** and replayed by `WM_PAINT`. That is not an
//  optimisation; it is what makes resize and window drag work at all. Dragging a window runs
//  a nested message loop inside Windows, during which `WM_PAINT` arrives synchronously --
//  and if painting required a fresh frame from Axiom, that frame could not be produced,
//  because the loop that would produce it has not returned. The window would show white.
//
//  So a frame is pushed at most once per iteration of the loop above and painted as often as
//  Windows asks. Content during a drag is one frame behind; the window never blanks.
//
//  ── text is UTF-8 going in ────────────────────────────────────────────────
//
//  `lemmaPushText` and `lemmaEditSetText` take UTF-8, the same as every `string` in the language.
//  Conversion to UTF-16 happens once at push time, not per repaint.
//
//  ── what is not here ──────────────────────────────────────────────────────
//
//  No menu bar, no dialogs, no clipboard, no drag and drop, no image drawing, no scroll
//  bars. Each is a self-contained addition to ui.c and does not change this shape. Images
//  in particular need a decode path, and `inflate` already exists for PNG's compression --
//  but a decoder is a separate piece of work.

module "lemma" version "0.1.0";

library "lemma";

//  ── the calling convention is not C's, and getting it wrong crashes ───────
//
//  Two rules, verified against `extralib/net.c`:
//
//    * **every scalar is 64 bits** across the boundary. `int` here is `int64_t` there.
//    * **`string` occupies two slots**: a byte pointer and a length. It is not
//      NUL-terminated on the way in, which is why a `string` parameter carries its own
//      length and a separate `int length` parameter would be redundant -- and, worse,
//      would shift every following argument by one slot.
//
//  The first version of this header declared explicit lengths and the C side used `int32_t`.
//  Both were wrong, and the symptom was an access violation writing to 0x10: the callee was
//  reading a font size where it expected an output pointer.
//
//  ── and at most 6 slots exist ─────────────────────────────────────────────
//
//  `kMaxExternalArgs` in VMStep.cpp is 6, so a native call cannot take more than six C
//  arguments. A rectangle's natural parameter list -- handle, x, y, w, h, colour, radius --
//  is seven, so the functions below take **packed pairs**: `xy` and `wh` are each two 32-bit
//  values in one 64-bit argument, low half first.
//
//  Do not call these directly. `lemma.ax` wraps every one of them in a function that takes the
//  readable list; the packing never escapes that file. `lemmaPack` / `lemmaUnpackLow` /
//  `lemmaUnpackHigh` are the only places the halves are touched.
//
//  `ptr T name, int count` is also two slots, `(T* data, int64_t count)`. The array is copied
//  across, not aliased, so a function taking one cannot write back into Axiom's array -- every
//  out-parameter in this header is therefore an explicit `ptr ... , int count` pair.


//===--- window ---------------------------------------------------------===//

//  Creates a window with `width` x `height` **client** pixels, not counting the title bar
//  and borders. Returns 0 on failure, which on Windows means the window class could not be
//  registered or there is no desktop to draw on.
//
//  The window starts hidden: a caller that builds the first frame before `lemmaShow` never
//  shows an empty background.
function lemmaCreateWindow(string title, int width, int height):int64;

function lemmaShow(int64 handle):void;

//  Destroys the window, its child controls and the back buffer. The handle is invalid
//  afterwards. Every path that ends the program should call this: leaked window resources
//  outlive the process's own bookkeeping and show up as a handle leak in a debugger.
function lemmaDestroyWindow(int64 handle):void;

//  Drains the OS message queue and returns 1 while the window is alive, 0 after it closed.
//
//  Non-blocking on purpose: it returns promptly so the caller can decide whether to draw.
//  A blocking wait would make an animation or a periodic update impossible.
function lemmaPump(int64 handle):int;

function lemmaWidth(int64 handle):int;

function lemmaHeight(int64 handle):int;

//  The window's DPI: 96 for the default scale, 120 at 125%, 144 at 150%. Per-monitor aware,
//  so this changes when the window moves to a different monitor -- watch for a resize event
//  and re-layout.
function lemmaDpi(int64 handle):int;

//===--- events ---------------------------------------------------------===//

//  Pops one event into `out`, which must hold at least 6 values (`count >= 6`). The array
//  is copied across the FFI boundary and not aliased, so the values are a snapshot:
//
//      out[0]  type (see the kLemmaEvent constants in lemma.ax; 0 means the queue was empty)
//      out[1]  x, in client pixels (mouse events)
//      out[2]  y
//      out[3]  virtual key code (key events)
//      out[4]  wheel delta, or the id of the text field that changed
//      out[5]  length of the event's text, in bytes -- 0 when it has none
//
//  Returns the type, or 0 when there are no events. A caller that ignores the return value
//  and reads `out` unconditionally will read stale values, so always check it.
function lemmaNextEvent(int64 handle, ptr int64 out, int count):int;

//  Copies the text of the event most recently returned by `lemmaNextEvent` into `buffer` as
//  UTF-8, returning the byte count. Valid only until the next `lemmaNextEvent`: the event queue
//  is a fixed ring and the slot is reused.
function lemmaEventText(int64 handle, ptr unsigned int8 buffer, int capacity):int;

//===--- the frame ------------------------------------------------------===//

//  Starts a frame: empties the command list. Between this and `lemmaEndFrame` the previous
//  frame is still what a paint would draw, so a nested loop during a resize sees a complete
//  picture rather than half of a new one.
function lemmaBeginFrame(int64 handle):void;

//  Hands the frame over and requests a repaint. `InvalidateRect` coalesces, so several
//  frames between two pumps cost one paint.
function lemmaEndFrame(int64 handle):void;

//  A filled rectangle. `argb` is 0xAARRGGBB as every design tool writes it; the alpha is
//  ignored, because GDI has no per-primitive alpha and pretending otherwise would draw black
//  where a caller expected translucency.
//
//  `radius` in device pixels, 0 for square corners.
function lemmaPushRect(int64 handle, int64 xy, int64 wh, unsigned int argb, int radius):void;

//  Text at `(x, y)`, where `y` is the **top** of the line box and not its baseline.
//
//  `flags` bit 0 selects a semibold weight; the rest is reserved. `sizePx` is in device
//  pixels -- multiply by `lemmaDpi(handle) / 96` for a logical size.
function lemmaPushText(int64 handle, int64 xy, string text, unsigned int argb,
                    int64 sizeFlags):void;

//  Restricts drawing to a rectangle. Every `lemmaPushClip` must be matched by a
//  `lemmaPushUnclip` in the same frame: the paint path tracks nesting, and an unbalanced push
//  leaves the rest of the frame clipped.
//  Colour arguments across the boundary are `int64`, not `unsigned int`: every scalar is 64
//  bits wide there. `lemma.ax` passes an `unsigned int` through and it zero-extends.
function lemmaPushCircle(int64 handle, int64 xy, int radius, unsigned int fill,
                         unsigned int outline):void;

function lemmaPushLine(int64 handle, int64 from, int64 to, int width,
                       unsigned int argb):void;

//  Registers an RGBA bitmap and emits a draw command. `pixelDims` packs the pixel width and
//  height; `wh` packs the destination size, which may differ -- a scaled image is resampled
//  with HALFTONE rather than aliased.
//
//  Pixels are **copied** into a DIB here, so the caller may free its buffer immediately. Six
//  slots: handle, xy, wh, pixelDims, rgbn, byteCount -- exactly the boundary's limit.
function lemmaPushImage(int64 handle, int64 xy, int64 wh, int64 pixelDims,
                        ptr unsigned int8 rgba, int64 byteCount):int;

function lemmaPushClip(int64 handle, int64 xy, int64 wh):void;

function lemmaPushUnclip(int64 handle):void;

//  How many commands the current frame has. For a test that asserts what the layout emitted
//  without needing a window on screen.
function lemmaFrameCommandCount(int64 handle):int;

//  Renders the retained frame into a 24-bit BMP and returns 1 on success.
//
//  This is how a visual change is verified without a screen: the same `lemma_replay` that
//  `WM_PAINT` uses draws into a memory bitmap, which is written to disk. A test can then
//  assert the image is not blank, or compare it against a stored one. No window has to be
//  visible, which is what makes it usable in CI -- and it is the same code path, so a
//  divergence between "what the test sees" and "what the user sees" is not possible.
function lemmaRenderToBmp(int64 handle, string path, int width, int height):int;

//===--- measurement ----------------------------------------------------===//

//  Measures UTF-8 text at `sizePx` device pixels, writing width and height into `out[0]` and
//  `out[1]`. `count` must be at least 2. Returns 1 on success.
//
//  **`handle` may be 0.** A screen-compatible DC is created the first time and reused, so
//  layout can be computed and asserted before any window exists. This is what makes the
//  layout engine testable in CI: layout is a pure function of measurement, and a layout that
//  only works with a window on screen can only be looked at, not verified.
function lemmaMeasureText(int64 handle, string text, int sizePx, ptr int64 out,
                       int count):int;

//===--- native text fields --------------------------------------------===//

//  Places a native `EDIT` control at `(x, y, width, height)`, created on first use and
//  keyed by `id`. The id is what comes back in the `arg` field of a text-changed event.
//
//  `visible` 0 hides the field without destroying it, so selection and undo history survive
//  a field being scrolled out of view.
//
//  Why a native control and not drawn text: the caret, the selection, the context menu, and
//  above all the **IME** -- Chinese and Japanese input go through IMM32, a state machine of
//  `WM_IME_*` messages with composition windows. That is two to three weeks of work whose
//  failure mode is "typing Chinese does not work". Everything else in this library is drawn;
//  this one thing is not, and the trade is deliberate.
//
//  At most 8 fields per window. Past that the call returns 0.
function lemmaEditPlace(int64 handle, int id, int64 xy, int64 wh, int visible):int;

//  Sets the text. Does **not** raise a text-changed event: the caller's own update must not
//  come back as if the user typed it.
function lemmaEditSetText(int64 handle, int id, string text):int;

//  Copies the field's current text out as UTF-8, returning the byte count.
function lemmaEditGetText(int64 handle, int id, ptr unsigned int8 buffer, int capacity):int;

//  Gives the field keyboard focus. A native control takes focus away from the parent, so a
//  field that should not have it must be explicitly hidden or the focus given elsewhere.
//
//  ── what a text field reports ──────────────────────────────────────────
//
//  Besides a text-changed event, a field reports that it **gained** focus (see the
//  `kLemmaEventEditFocus` constant). This is not a nicety: a native control takes the keyboard
//  by itself when clicked, so without the event the caller's record of which widget is focused
//  goes stale the first time someone clicks a field rather than tabbing to it, and from then on
//  the focus ring and the Tab order disagree with the real one.
//
//  Tab and Enter inside a field are forwarded to the parent window as ordinary key events,
//  because an EDIT consumes both and this library runs no dialog manager. So `lemmaFocusNext`
//  works while a field has the keyboard, which is where a user pressing Tab actually is.
function lemmaFocusEdit(int64 handle, int id):int;
