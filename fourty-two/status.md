# Fourty-Two browser status

## Current result

The Llama Chat interface at `http://elprado.local:8080` works reliably across multi-turn conversations, with streaming `/v1/chat/completions`, Enter-to-send and single-click Send button submission, a working `+` floating action menu (`Add files` via native file picker / `FileReader` and `System Message`), clean composer resets, and zero console errors.

Verified checks:

```sh
make -j$(nproc) fourty_two
./bin/fourty-two --headless-test
./bin/fourty-two --headless-chat-test http://elprado.local:8080 3
```

- **61/61** offline headless self-test checks pass (`--headless-test`).
- **3/3** live multi-turn chat sends + live `+` dropdown menu verification against `http://elprado.local:8080` pass (`--headless-chat-test`), covering Turn 1 (Enter key), Turn 2 (submit button click), Turn 3 (Enter key), `+` menu open/positioning, Escape & outside-click dismissal, `Add files` native dialog + `FileReader` attachment rendering, `System Message` activation, and 0 console errors.
- Live long-response GUI streaming benchmark (`--perf-prompt "Write me a generalize python crud application" http://elprado.local:8080`, `7,492` peak DOM nodes) completes cleanly with **0 UI freezes >200ms** (`197.5ms` max gap vs `2,853ms` runaway freeze / `389` continuous >200ms baseline freezes) and **`PageView::render` avg `6.6ms` / max `10.4ms`** (down from `214.9ms` avg / `226.6ms` max — **32.6× faster**).
- Clean GUI load, `+` menu overlay, desktop expanded left sidebar (`1240x860`, `--screenshot-click "aside button"`), and narrow/tiled mobile menu button + slide-out drawer (`729x910`, `--screenshot-click "button[aria-label='Expand navigation']"`) verified via `--screenshot --size WxH` against `http://elprado.local:8080` with 0 console errors.
- Compile-time diagnostic tracing (`-DFT_DEBUG_EVENTS`) compiles cleanly.

## Root cause of prior eventing & repeat-send failures

Inspection of the Llama Chat bundle (Dexie 4 + Svelte 5 + CodeMirror 6) exposed the underlying architectural root causes:

1. **`queueMicrotask` shadowed QuickJS-NG's native implementation with `Promise.resolve().then(...)`**:
   - QuickJS-NG 0.15.0 already ships a native C `queueMicrotask` backed by `JS_EnqueueJob`.
   - Fourty-Two overwrote `globalThis.queueMicrotask` with a JS wrapper calling `Promise.resolve().then(...)`.
   - Inside a transaction scope, Dexie's PSD zone switcher temporarily replaces `globalThis.Promise` with `Dexie.Promise` and patches `NativePromise.resolve = Dexie.Promise.resolve`.
   - Every `queueMicrotask()` call inside a Dexie transaction (Dexie's own scheduler, zone-echoing unwind `lt()`, await counter `st()`, and Svelte 5's reactive DOM batcher) was therefore hijacked into `Dexie.Promise`, stranding microtasks, leaving stale `M.trans` zone state, and causing `_reculock` / `PrematureCommitError` failures on repeat sends.
2. **Non-standard IndexedDB transaction lifecycle and Dexie-internal workarounds**:
   - The previous shim mixed synchronous/microtask/timer completion, bypassed transaction state transitions, lacked spec key ordering (`number < Date < string < binary < Array`, breaking Dexie's `IDBKeyRange.bound(-Infinity, [[]])`), and mutated Dexie private internals (`zone.trans._reculock`, `tx._completed = false`, `__ftResetPromiseZone`).
3. **Incomplete DOM eventing and task scheduling**:
   - `addEventListener` ignored `{ capture, once, passive, signal }` and `{ handleEvent }`.
   - `Event.prototype.stopPropagation` / `stopImmediatePropagation` were no-ops, `e.cancelBubble` (used by Svelte 5's delegated event dispatcher) was missing, `currentTarget` was an own data property instead of a configurable prototype getter, `el.dispatchEvent` did not capture or bubble, and browser-dispatched events were plain objects rather than `Event`/`MouseEvent`/`KeyboardEvent` instances.
   - `BrowserTab::schedule_timer_wakeup()` clamped wakeups to 16–1000 ms, spawned a detached thread per tick, and dropped earlier 0 ms wakeups whenever a longer timer was already armed.
4. **Unwired streaming `fetch()` and `AbortController`**:
   - `BrowserTab` buffered full responses with a 20 s curl timeout instead of wiring `NetRequest::on_headers`, `on_chunk`, and `abort_flag` to `JsEngine::deliver_fetch_headers/chunk/end` and `on_fetch_abort`.
5. **GUI composer & mid-click render hazards**:
   - `ContentEditableBox` did not dispatch `keydown` `Enter`, clicking styled `<button>` `PageBlock`s did not blur the composer to flush pending text, and synchronous DOM re-renders inside widget callbacks could tear down widgets mid-click.

## Architecture rework completed

### Event loop, microtask checkpoint, and macrotask queue (`fourty-two/js_quickjs.cpp`, `fourty-two/browser_tab.cpp`)

- Restored QuickJS-NG's native C `queueMicrotask` (`JS_EnqueueJob`) and removed all Dexie-specific hacks (`pendingMicrotasks`, `__ftDrainMicrotasks`, `__ftFlushTransactions`, `__ftResetPromiseZone`, and private `Promise.PSD` mutations).
- Added RAII `ExecScope` execution depth tracking and re-entrancy guards so microtask checkpoints run strictly when JS execution depth returns to 0 (matching WHATWG HTML).
- Added a real FIFO macrotask queue (`__ft_enqueue_task`), unified sequence ordering with `setTimeout`/`setInterval` (now supporting extra callback arguments), and a separate `requestAnimationFrame` queue passing `performance.now()` timestamps.
- Replaced detached sleep threads in `BrowserTab` with immediate coalesced `nanogui::async` wakeups for 0 ms tasks and a single preemptible, cleanly joined wakeup thread (`std::condition_variable::wait_until`) for future timers.
- Added `MessageChannel`, `BroadcastChannel`, cycle-safe `structuredClone`, and full `AbortSignal` (`abort()`, `timeout()`, `any()`, `EventTarget` semantics).

### W3C IndexedDB 3.0 in-memory implementation (`fourty-two/js_quickjs.cpp`)

- Implemented the full transaction state machine (`active` -> `inactive` -> `committing` -> `finished`) with end-of-turn deactivation immediately after the microtask checkpoint and macrotask-delivered `complete`/`abort` events.
- Implemented strict per-transaction FIFO request execution, synchronous value cloning, `ConstraintError` on duplicate `add()` / unique indexes, `ReadOnlyError` / `TransactionInactiveError`, rollback snapshots on `abort()`, `multiEntry` indexes, spec key ordering (`cmpKey`), full cursor directions (`next`, `prev`, `nextunique`, `prevunique`, `continue`, `continuePrimaryKey`, `advance`, `update`, `delete`), and spec-compliant `versionchange` upgrade ordering.

### Unified DOM event system (`fourty-two/js_quickjs.cpp`)

- Replaced fragmented dispatch paths with a single W3C DOM dispatcher supporting capture -> at-target -> bubble phases, `stopPropagation()` vs `stopImmediatePropagation()`, `cancelBubble`, configurable `Event.prototype.currentTarget` getter (compatible with Svelte 5 delegation), `composedPath()`, `{ capture, once, passive, signal }`, `{ handleEvent }`, deduplication, real `Event`/`MouseEvent`/`KeyboardEvent`/`InputEvent`/`FocusEvent`/`SubmitEvent` instances, `document.activeElement`, `focus()`/`blur()`, and default submit behavior on `button.click()`.

### Streaming `fetch()`, abort, and GUI responsiveness (`fourty-two/net.*`, `fourty-two/browser_tab.*`, `fourty-two/page_view.*`)

- Wired `NetRequest::on_headers`, `on_chunk`, and `abort_flag` in `BrowserTab` to `deliver_fetch_headers/chunk/end` and `on_fetch_abort`, with dedicated tracked streaming threads in `NetClient` so long-lived SSE streams never starve regular HTTP fetches and abort cleanly on navigation/close.
- Added `ContentEditableBox` in `page_view.cpp` to sync CodeMirror and dispatch `keydown` `Enter`/`Escape` events, blurred focused editors on styled button mouse-down, deferred DOM widget rebuilds out of widget callbacks, throttled streaming re-renders (~40 fps with trailing flush), and held off widget rebuilds while the primary mouse button is pressed so Send/Stop clicks are never swallowed mid-click.

### Floating overlays, pointer events, and file attachments (`fourty-two/css.*`, `fourty-two/dom.h`, `fourty-two/js_quickjs.cpp`, `fourty-two/page_view.*`, `fourty-two/browser_tab.*`, `fourty-two/browser_app.*`)

- Added CSS `left`/`top`/`right`/`bottom`, `cursor: pointer`, and `transform`/`translate` (`translate`, `translate3d`, `translateX`, `translateY`) parsing plus `-200%` unpositioned sentinel detection.
- Added viewport-relative layout rect tracking on `DomNode` synced from `PageView::perform_layout()`, backing `DOMRect`/`DOMRect.fromRect`, `getBoundingClientRect()`, non-empty `getClientRects()` (fixing Floating UI's `hide` middleware), `offsetWidth`/`offsetHeight`/`clientWidth`/`clientHeight`, live `window.innerWidth`/`innerHeight`, `ResizeObserver` notifications, `NodeFilter` + `document.createTreeWalker`, `getComputedStyle` defaults, and `hidden`/`tabIndex`/`multiple`/`accept`/`files` properties.
- Implemented `PointerEvent` / `MouseEvent` dispatch (`pointerdown`/`mousedown` on press; `pointerup`/`mouseup`/`click` with `detail: 1` and real viewport `clientX`/`clientY` on release) at leaf `PageBlock`s without duplicate ancestor dispatches, matching `bits-ui` trigger, menuitem, and outside-click dismissal semantics, plus `Escape`/keyboard routing from `BrowserApp`.
- Promoted `bits-ui` floating overlays (`[data-bits-floating-content-wrapper]` and fixed menus/dialogs) to a z-ordered overlay layer in `PageView` rendered on top of the main flow with viewport clamping, drop shadow, menu-item hover highlight, and top-down hit testing.
- Upgraded `Blob`/`File` to lossless `Uint8Array` storage, implemented `FileReader` (`readAsText`, `readAsArrayBuffer`, `readAsDataURL`), and wired `<input type="file">.click()` to `nanogui::file_dialog` with JS timeout suspension and modal re-entrancy guards (`m_in_modal_dialog`).

### Streaming & large-DOM performance optimization (`fourty-two/css.*`, `fourty-two/dom.*`, `fourty-two/page_view.*`, `fourty-two/browser_tab.*`, `fourty-two/browser_app.*`, `fourty-two/js_quickjs.cpp`, `include/nanogui/document.h`, `src/document.cpp`)

- **Frame-paced single-flight event loop & adaptive SSE coalescing (`browser_tab.*`, `browser_app.cpp`)**: replaced unbounded per-chunk/timer `nanogui::async` queue flooding (which caused exponential multi-second backlog spirals up to `2,853ms` inside `nanogui::mainloop()`) with a single-flight `m_tick_queued` / `m_ticked_in_async` gate, frame-budgeted phase yielding between stream chunk delivery, `tick_timers`/`rAF`, and `PageView::render`, header-gated `StreamChunkBuf` draining, and adaptive post-delivery SSE coalescing (`33–120ms`).
- **CSS engine overhaul (`css.*`, `dom.*`)**: cached parsed `Stylesheet` across DOM updates (`2,530.8ms` -> `0.4ms` total CSS parse), added copy-on-write parent-linked `ComputedStyle::VarScope` with constant-universal rule bitmask skipping, pre-parsed `:not()` / `:where()` / `:is()` selectors, indexed `:root` / `[attr]` / `:where()` rules, pruned unsupported-only dead rules, converted `apply_decl()` to a `CssPropId` switch table over pre-lowercased values, added a 64-bit ancestor class bloom filter (`ComputedStyle::ancestor_class_bloom`), reordered `:where()/:is()` before `:not()` in `match_simple()`, and lifted ancestor checks out of `~`/`+` sibling loops.
- **DOM, rendering & JS hot paths (`dom.*`, `page_view.*`, `js_quickjs.cpp`, `document.*`)**: O(1) sibling pointers (`child_idx`), in-place `set_text_content`, spec-exact middle-sibling `ComputedStyle` sharing cache, cached `ContentEditableBox` `Theme` and failed inline `<svg>` decodes, vertical viewport line culling in `nanogui::Document::draw()`, cached `.classList` / `.dataset` JS helpers, and native C++ UTF-8 `TextDecoder` / `TextEncoder`.

### Responsive `matchMedia`, left sidebar hover/drawer, and SVG/CSS polish (`fourty-two/js_engine.h`, `fourty-two/js_quickjs.cpp`, `fourty-two/browser_tab.*`, `fourty-two/css.*`, `fourty-two/page_view.*`, `fourty-two/browser_app.*`, `fourty-two/main.cpp`)

- Replaced the stub `window.matchMedia()` with a live `MediaQueryList` + `MediaQueryListEvent` evaluator supporting width/height/range queries (`min-width`, `max-width`, `width >= 48rem`), `prefers-color-scheme` (wired to Fourty-Two's dark-mode state), `hover`, `pointer`, `orientation`, and live `'change'` + `window` `'resize'` notifications on viewport resize or theme switch (`JsEngine::notify_viewport_changed()`).
- Upgraded the DOM JS prototype chain to two levels (`dom_proto` -> `base_proto` = `Node.prototype`/`Element.prototype`/`HTMLElement.prototype`) so element-specific IDL setters (`disabled`, `value`, `checked`, `hidden`, `inert`, `open`, `placeholder`, `readOnly`, `required`, `selected`, `content`) live below `HTMLElement.prototype`, allowing Svelte 5's `get_setters()` to call `el.disabled = false` (removing `disabled`) instead of falling back to `setAttribute('disabled', 'false')` (which previously blocked clicks on Send, sidebar `L`, and model selector buttons).
- Live-synced `ContentEditableBox` keystrokes into CodeMirror (`ce_live_input`) without tearing down the focused editor mid-typing, preserved focused `ContentEditableBox` across background renders, and evaluated `PageBlock` button `disabled` state after blurring focused inputs on click.
- Added CSS `env(..., fallback)` length parsing (resolving `--safe-area-top` / `--corner-control-top`), `pointer-events: none`, and paren-balanced `transform: translate*()` parsing (resolving `translateX(min(80dvw, 20rem))`).
- Dispatched non-bubbling `mouseenter`/`mouseleave` from `PageBlock::mouse_enter_event()` with a zero-cost direct-listener check in `QuickJsEngine::dispatch_pointer_event()` so hovering the collapsed desktop sidebar reveals the icon rail and swaps the Llama toggle icon.
- Added floating-overlay support for expanded mobile drawers (`aside.is-expanded`, full-height flush left dock), fixed corner controls (mobile top-left menu toggle button shifted by transformed ancestor `translateX`), wider `role="dialog"` modals, canonical camelCase SVG attribute serialization (`viewBox`, etc.) fixing `viewBox`-only inline SVG icons, `Element.prototype.getContext` (`null`), and `<meta>.content` getter/setter.

## Diagnostics

Transaction and event tracing remains available behind `-DFT_DEBUG_EVENTS` (inert in standard builds), and live GUI streaming benchmarks can be reproduced with `--perf-prompt "<prompt>" <url>`.
