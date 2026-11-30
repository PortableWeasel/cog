# PoC 4 — Hierarchical config commit/rollback

## What it proves

- `set(path, value)` / `delete(path)` on dotted paths such as
  `providers.openai.base-url`.
- Staged changes live in a **candidate** tree and are invisible to readers
  until a successful commit (review-before-apply).
- **Validators registered per subtree** run against the candidate at
  commit time.
- **Atomic commit** — a validator rejection or an allocation failure leaves
  the running tree bit-for-bit untouched.
- **Rollback** restores the previous known-good running tree.


## Building and running

```bash
cmake -B build -DCOG_BUILD_POC_CONFIG_TREE=ON
cmake --build build
ctest --test-dir build -R config-tree -V        # unit/acceptance tests
./build/pocs/config-tree/config-tree-demo       # narrative walk-through
```

Both targets build with the project's strict warning set
(`-Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wmissing-prototypes
-Wstrict-prototypes ...`). Enable `-DCOG_ENABLE_WERROR=ON` and
`-DCOG_ENABLE_ASAN=ON` to prove warning- and memory-cleanliness.


## Acceptance check

- [x] `set(path, value)`, `delete(path)`, `show()`, `commit()`, `rollback()`
      on a dotted-path tree.
- [x] Commit copies candidate to running after running registered validators.
- [x] Rollback restores the previous running tree.
- [x] C data structure and memory ownership model documented.
