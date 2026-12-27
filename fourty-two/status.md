# Fourty-Two browser status

## Current result

The Llama Chat page at `http://elprado.local:8080` now sends a message successfully. In a clean GUI run, the user bubble appeared, the assistant streamed and rendered a complete response with token statistics, and the composer returned to `Type a message...`.

The 30-check headless self-test passes:

```sh
make -j$(nproc)
./bin/fourty-two --headless-test
```

A follow-up message in the same chat still stalls before its `/v1/chat/completions` request. Repeat-send transaction handling is the remaining work item. The current source includes an experimental `__ftResetPromiseZone` helper for testing task-boundary context restoration; it is not yet a verified fix.

## Fixes completed

### CodeMirror and Svelte composer synchronization

The visible native TextBox previously changed while Svelte continued to see an empty composer value. The app's send guard therefore returned without creating a message.

- `fourty-two/browser_tab.cpp` now routes contenteditable `input` events through `JsEngine::sync_contenteditable()`.
- `fourty-two/js_quickjs.cpp` updates the CodeMirror `EditorView` through its transaction API, which invokes the app's normal `onChange` binding. It also keeps the node's form value synchronized.
- `fourty-two/page_view.cpp` no longer replaces the CodeMirror DOM directly with `set_text_content()` on every native edit.
- Before rendering, `fourty-two/browser_tab.cpp` synchronizes native contenteditable widgets from the DOM. This clears the native composer after JavaScript clears it following a send.

### Chat transition and formatting APIs

Two missing browser APIs blocked later parts of the chat flow:

- `Element.animate()` and `getAnimations()` were added using the existing `Animation` shim. The empty-chat transition now completes without the earlier `TypeError: not a function`.
- `Intl.NumberFormat` and `Intl.DateTimeFormat` shims were added. This fixed the later `ReferenceError: Intl is not defined` and allowed response metrics to render.

### IndexedDB and Dexie transaction handling

The original in-memory IndexedDB shim completed transactions on a fixed zero-delay timer. Dexie could then report `PrematureCommitError` or `TransactionInactiveError` while it still had work queued.

The shim now:

- Delivers request success as a timer task rather than a microtask.
- Tracks pending requests per transaction.
- Supports explicit `IDBTransaction.commit()` requests.
- Queues transaction completion and flushes it at the engine's microtask checkpoint after pending work drains.
- Drains promise jobs after each timer callback, not only after the whole timer batch.
- Tracks `queueMicrotask()` callbacks so they can be drained explicitly before transaction completion.
- Resets completed transaction and current Dexie wrapper state so subsequent operations can proceed in this in-memory implementation. This includes active state, reentrant locks, blocked requests, and wait queues.

These changes allow conversation creation, root/user/assistant message writes, parent updates, and conversation updates to complete. They fixed the first full send and response. Repeat-send behavior remains under investigation; this area is still compatibility-sensitive and should be covered by real chat tests when changed.

### Task boundaries, callbacks, and completion ordering

The IndexedDB failures were not a single timeout bug. Several different orderings were reproduced and ruled out:

- The original shim delivered request success with `queueMicrotask()` and completed each transaction with `setTimeout(0)`. After `messages.get`, the next write never ran. Delivering request success as a timer task and draining promise jobs after every timer allowed the write sequence to continue.
- A zero-delay completion could run before Dexie's transaction-active check. That produced `PrematureCommitError: Transaction committed too early`.
- Requiring explicit `commit()` fixed Dexie's table operations, but native-style `J.transaction(...)` calls do not all make that explicit request. Those transactions then stayed open and the send pipeline stalled waiting for their completion promise.
- Two-task, 10 ms, 50 ms, and 250 ms automatic-completion delays were not reliable. Short delays still completed before Dexie's callback. Longer delays could complete in the middle of a later branch whose requests were running in nested transactions.
- Queuing the completion check as a native promise job sometimes left it queued indefinitely. Moving it to a timer made it run, but reintroduced the premature completion. The working approach is a completion queue flushed by C++ at the microtask checkpoint, after pending JavaScript jobs have drained.

Dexie has two scheduling layers: native promises and its own promise/zone scheduler. Its `oncomplete` wrapper can flush pending callbacks after setting `active = false`, which is too late for callbacks that need the transaction to remain active. The shim therefore tracks `queueMicrotask()` callbacks and drains them before flushing transaction completion. Guards prevent a callback from running twice if its native promise job also executes.

A separate problem occurred after the final database write. The branch's active check passed, `complete` fired, and then `updateCurrentNode()` ran with `M.trans` still pointing at the now-inactive transaction. This was a stale Dexie promise-zone context, not a failed database write:

- Resetting the promise zone before completion broke Dexie's own active check and caused nested transactions to finish early.
- Resetting it after completion allowed the first branch to continue, but later outer transactions could auto-complete while their callbacks were still using nested transactions.
- Reusing the completed wrapper exposed another callback issue: `_reculock` remained at 1, so the assistant write stopped in `_locked()` instead of throwing. Clearing active state, reentrant locks, blocked functions, and wait queues allowed the first complete response.

Browser task boundaries normally return execution to the global promise zone. Fourty-Two's manually driven timers and completion callbacks can preserve a transaction's zone across those boundaries. The experimental `__ftResetPromiseZone` helper is intended to restore the root zone at timer task boundaries. It has only been added, not called or verified, so it is not described as a fix.

The repeat-send stall shows that completion delivery and context restoration still need a unified solution. Adjusting delays independently does not address both requirements.

### Regression tests

`fourty-two/main.cpp` now also checks:

- `Intl.NumberFormat` formatting.
- `Element.animate()` behavior.
- CodeMirror contenteditable synchronization.
- Sequential IndexedDB reads/writes and transaction completion.

The original URL, DOM, CSS, JavaScript, event, form, timer, and iframe checks still pass.

## Diagnostics

Transaction, event, and module tracing is retained behind the compile-time `FT_DEBUG_EVENTS` macro and is disabled in normal builds. Diagnostic JavaScript checks remain inert unless the corresponding C++ diagnostic build enables `__ftDebugEvents`.

Preprocessor directives cannot be embedded inside the raw JavaScript string itself; the C++ `#ifdef` controls activation, while JavaScript checks read the debug flag.

## QuickJS-NG assessment

The bundled engine is QuickJS-NG 0.15.0. The failures reproduced so far point to Fourty-Two's browser shims and event-loop compatibility rather than a demonstrated QuickJS-NG engine defect. No engine update was made.

## Remaining work

1. Verify and fix repeat sends in an existing chat. The follow-up user bubble is created, but no second completion request is issued.
2. Re-run both headless tests and a clean two-send GUI scenario after the transaction work is finished.
3. Keep the compile-time diagnostics available for tracing Dexie transaction state and the completion queue.
