# Object Model and Thread Registration

`joblet_tree_t` and `joblet_thread_context_t` are caller-owned objects with no hidden global state or thread-local storage.

```cpp
joblet_tree_t<4> tree(num_workers);
joblet_thread_context_t<4> context(tree);
tree.add(context, joblet, uint32_t(joblet_priority_t::normal));
```

## Caller-owned thread registration

Thread-to-subtree assignment lives in `joblet_thread_context_t` rather than `thread_local` storage, which avoids an indirect TLS resolver call and an inlined lazy-init path on every `add` and `try_remove`.

* **Binding is the context's operation:** `context.initialize(tree)` and the `joblet_thread_context_t(tree)` constructor bind via `friend` access to the tree. Re-initializing resets an existing context cleanly for reuse across trees.
* **Deterministic placement:** `initialize(tree)` assigns subtrees round-robin from a per-tree counter (`m_num_registered_threads`), so pools can pre-register all contexts up front on one thread.
* **Explicit subtree index:** `initialize(tree, subtree_index)` binds to a chosen subtree without reading or advancing the counter. Out-of-range indices wrap modulo the subtree count; only a zero-subtree tree refuses binding (`false` / `!is_valid()`). Two contexts bound to one subtree start at the same lane and separate on their first removal.

## Single hot-path validation check

The entire hot-path guard is one comparison: `context.m_tree != this`. Because a failed or uninitialized context leaves `m_tree` null, this single test rejects unregistered contexts, failed bindings, and contexts bound to a different tree, while loading `m_subtrees` directly off `this` with no dependent load.

* With `k_validate_context` `true` (default), a mismatch tail-jumps to `joblet_impl::invalid_context_trap` (not marked `[[noreturn]]` so callers keep no stack frame).
* With `k_validate_context` `false`, the check becomes a debug `assert`.
* Debug builds (`!NDEBUG`) also check a monotonic `uint64_t` tree generation ID on every call and assert in `~joblet_tree_t()` that no unflushed context remains.

## Allocation and non-movability

The implementation lives as private member functions across focused headers under `includes/joblet/impl/`, with `inline` constants and helpers in `namespace joblet_impl` to preserve ODR.

The constructor allocates the payload via aligned `operator new`. Alternatively, `make` constructs the tree in a caller-owned buffer sized by `constexpr calculate_size`, and `destroy` runs the destructor without freeing memory. Allocation failure produces a zero-subtree tree reported by `is_valid()`. `joblet_tree_t` and both context types are neither copyable nor movable because bound contexts hold the tree's address.
