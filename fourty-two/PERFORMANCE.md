# Fourty-Two Performance Analysis

## Bottom line

The biggest general-purpose win is **incremental style/layout/rendering**, followed by **retained painting and compositing**. Multi-process architecture is valuable, especially for keeping one tab from blocking others, but it will not fix the current whole-page rebuild cost.

A good long-term target is:

- Browser/UI process: windows, tabs, input, native controls, networking, GPU presentation.
- Renderer per tab or site: QuickJS, DOM, style, layout, paint-list generation.
- Compositor thread: scrolling, transforms, damage, presentation.
- Small raster/decode worker pool: tiles and images.

## What the code does now

- QuickJS runs on the GUI thread and directly manipulates `DomNode` objects through `JsEngine`: `fourty-two/js_engine.h:55`, `fourty-two/js_quickjs.cpp:845`.
- Every DOM mutation sets a coarse dirty flag: `fourty-two/dom.cpp:55`.
- A dirty document destroys and recreates the entire NanoGUI widget tree, including recomputing style and rebuilding subframes: `fourty-two/page_view.cpp:2543`, `fourty-two/browser_tab.cpp:584`.
- Layout walks the widget tree and synchronizes every rendered node's rectangle: `fourty-two/page_view.cpp:2911`.
- Painting has vertical culling, which is good, but the full DOM/widget tree is still constructed and traversed: `fourty-two/page_view.cpp:2995`.
- `PageView`, `PageBlock`, and `PageText` are live widgets, bypassing NanoGUI's retained draw-list cache: `fourty-two/page_view.cpp:113`, `fourty-two/page_view.cpp:338`, `src/widget.cpp:657`.
- Image decoding and texture creation happen synchronously on the GUI thread: `fourty-two/browser_tab.cpp:887`.
- Every tab is ticked whenever the browser draws, including background tabs: `fourty-two/browser_app.cpp:751`.

## Recommended priorities

### 1. Incremental DOM, style, and layout updates — highest general payoff

Replace the single document dirty bit with mutation records:

- Text changed.
- Attribute/style changed.
- Subtree inserted or removed.
- Stylesheet changed.
- Structure affecting siblings or ancestors changed.

Then reconcile widgets by `DomNode::uid` instead of deleting everything.

Particularly valuable fast paths:

- **Text-only update:** update the relevant `PageText`/`Document` run, invalidate its line layout, and reflow only affected ancestors.
- **Paint-only style change:** update colors/borders without rebuilding children.
- **Subtree insertion/removal:** build or discard only that subtree.
- **Class/attribute change:** invalidate the element and only descendants/siblings that matching selectors can affect.
- **Unchanged style:** retain `ComputedStyle` using stylesheet, parent-style, viewport, and mutation versions.

Layout should similarly retain measurements when `(content, style, available width)` is unchanged. `sync_layout_rects()` can update damaged branches rather than walking every widget after every layout.

This also removes the need for some rebuild-specific focus preservation and mid-click workarounds. It is the most important commercial-browser technique applicable here.

### 2. Background-tab throttling and centralized scheduling — small, immediate win

Add explicit tab visibility states:

- Foreground: normal timers, frame-aligned `requestAnimationFrame`.
- Hidden: no rAF, throttle timers, skip rendering until visible.
- Frozen after a grace period: suspend ordinary JS work where semantics permit.
- Optionally discard inactive documents under memory pressure and restore them on activation.

Replace the per-tab wakeup thread with one scheduler and a deadline-ordered timer queue. Timer selection currently scans vectors repeatedly in `fourty-two/js_quickjs.cpp:293`; a heap or ordered queue will scale better with many timers.

Also separate:

1. Input and event dispatch.
2. Due JS tasks.
3. rAF callbacks.
4. Style/layout.
5. Paint.

That gives input priority and avoids doing all phases simply because `BrowserApp::draw()` happened to run.

### 3. Worker-thread image decoding and shared caches

The network download is asynchronous, but decoding PNG/JPEG/WebP/HEIF/SVG and creating the NanoVG image occurs later on the GUI thread.

Use this pipeline:

1. Network worker obtains encoded bytes.
2. Decode worker produces RGBA plus dimensions.
3. GUI thread performs only `nvgCreateImageRGBA`.
4. Publish the texture and invalidate the affected layout/paint region.

Add a bounded, shared cache across tabs:

- Encoded bytes where useful.
- Decoded RGBA, optionally size-limited.
- GPU textures per NanoVG context.
- LRU eviction and failed-decode entries.

This avoids duplicate downloads, decodes, and copies across tabs. Downsample large images to their required display size where practical.

### 4. JavaScript bytecode and DOM lookup caches

Several targeted caches should be relatively inexpensive:

- **Precompile the large web-shim bundle.** Every navigation currently destroys the runtime, creates another, and evaluates the shims again: `fourty-two/js_quickjs.cpp:112`, `fourty-two/js_quickjs.cpp:5711`.
- Cache compiled external scripts by URL plus source hash/validator.
- Cache inline event-handler functions; they are currently compiled on every dispatch at `fourty-two/js_quickjs.cpp:1044`.
- Cache parsed selectors.
- Maintain a document ID index instead of recursively scanning for every `getElementById`: `fourty-two/dom.cpp:687`.
- Consider versioned results for repeated, unchanged selector queries.

QuickJS-NG already exposes the required `JS_WriteObject`, `JS_ReadObject`, and `JS_EvalFunction` bytecode APIs.

One memory improvement belongs here too: `m_node_wrappers` holds strong JS references until realm teardown. Use weak wrapper retention so removed DOM nodes can be collected, and schedule non-urgent GC during idle periods rather than after large mutation bursts.

### 5. Retained paint lists, damage tracking, then compositing

Before adding rendering threads, make ordinary frames cheaper:

- Record static `PageBlock` subtrees into NanoVG draw lists.
- Rebuild a list only when that subtree's paint changes.
- Replay unchanged lists during scrolling and unrelated DOM updates.
- Track dirty rectangles so small changes do not invalidate the whole page.
- Retain text shaping/line-layout results across widget reconciliation.

The existing vertical culling remains useful, but retained paint reduces both tessellation and repeated text work.

After that, add tiled rasterization for long pages. A compositor can then scroll existing tiles while newly exposed tiles are rasterized, instead of repainting the entire visible page on every scroll frame.

## Multi-process JavaScript: worthwhile, with the right boundary

Moving **only QuickJS** to another thread or process would be awkward today. DOM methods are synchronous, bindings contain direct `DomNode` pointers, and GUI layout reads the same DOM. A naive split would produce races or synchronous cross-thread calls on nearly every DOM operation.

Move the whole content engine together:

**Renderer owns**

- QuickJS runtime.
- DOM and event loop.
- CSS and layout state.
- Paint/display-list generation.
- Renderer-side geometry queries such as `getBoundingClientRect()`.

**Browser owns**

- NanoGUI window and tab chrome.
- Input collection and native dialogs.
- Network service.
- GPU resources and presentation.
- Renderer lifetime and hang/crash recovery.

The main messages should be coarse:

- Input events and viewport changes, browser → renderer.
- Versioned frame commits and damage, renderer → browser.
- Resource requests and responses.
- Focus/editing synchronization for native controls.

Use shared memory for large paint lists, RGBA images, and tile surfaces. Keep only the newest pending frame commit and discard stale commits under load.

A **renderer thread per tab** is a useful first implementation of this boundary. The same protocol can later use IPC and one process per tab, eventually grouping processes by site for cross-origin iframe isolation. Processes additionally provide crash containment, memory isolation, and the ability to kill a hung renderer.

## Rendering threads: split compositing from content rendering

Avoid concurrently using the existing NanoGUI context or NanoGUI widget tree.

A cleaner split is:

- Content/renderer thread produces immutable paint lists.
- Raster workers convert paint tiles into cached surfaces.
- Compositor owns presentation and handles scroll/transform updates.
- GPU uploads occur on the designated graphics thread with its own context ownership rules.

This lets scrolling remain smooth even while JavaScript or layout is busy. It also provides a natural migration path toward a separate GPU or compositor process later.

For JavaScript parallelism specifically, **Web Workers** are a smaller addition: independent QuickJS runtimes with `postMessage`/`structuredClone`, optionally `SharedArrayBuffer`. They benefit pages that explicitly move computation into workers; they do not accelerate arbitrary main-thread page scripts automatically.

## Suggested implementation order

1. Background-tab throttling and centralized frame scheduling.
2. Asynchronous image decode plus shared caches.
3. QuickJS bytecode, selector, and ID caches.
4. UID-based widget reconciliation with text-only and paint-only fast paths.
5. Incremental style/layout and retained paint lists.
6. Compositor/raster split.
7. Renderer threads, followed by renderer processes using the same protocol.
8. Back/forward cache and persistent HTTP connection/cache improvements for navigation performance.

The existing streaming benchmark shows that prior optimizations already reduced average `PageView::render` substantially. The remaining rankings should therefore be validated per workload with separate compile/execute, style, layout, paint, raster, and image-decode timings—but architecturally, incremental updates and retained painting offer the broadest next gains.
