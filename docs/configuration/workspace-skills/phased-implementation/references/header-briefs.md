# Header briefs for parallel spawning

Phase 3 spawns one child per diagram block in a single delegate call. Each task carries the goals note, the overview SVG, and this brief filled in for that module.

## Brief template

- Module: <block id>
- Create: <exact header file path> (the only file you may create or modify)
- Owns: public types, functions, and constants this module exports
- Calls: <block ids>
- Called by: <block ids>
- Error contract: what can fail here, and how errors surface (return codes, exceptions, Result types, status fields)
- Invariants: pre/post conditions worth documenting

## Child rules

- Declarations only: types, signatures, constants, and doc comments. No function bodies, no logic, no files outside the assigned path.
- Doc-comment every public symbol: purpose, parameters, returns, failure modes, invariants.
- Refer to other modules only by their diagram block ids; do not invent new modules or files.
- If a decision cannot be made from the brief, pick the simplest option and record it in a TODO comment that names the question.

## Doc comment conventions (Doxygen or equivalent)

| Language | Convention |
| --- | --- |
| C / C++ | Doxygen `/** ... */` with `@brief`, `@param`, `@return`, `@throws`, `@note`, `@invariant` |
| C# | XML docs: `<summary>`, `<param>`, `<returns>`, `<remarks>` |
| Java | Javadoc `/** ... @param ... @return ... @throws ... */` |
| JS / TS | TSDoc `/** ... @param ... @returns ... @throws ... */` |
| Python | Docstrings (summary line first) and full type hints; the "header" is the module's public API in `__init__.py` or a `.pyi` stub |
| Go | Doc comments starting with the identifier name; `// Package <name>` at file top |
| Rust | `///` on items, `//!` at module top; doc examples where a signature is hard to read |

When the project already has a doc convention, follow it instead of this table.
