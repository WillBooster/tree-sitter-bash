## Maintenance Scope

This fork maintains only full parsing, and keeps the parser small and fast. When these conflict, prefer, in order: the properties below, a smaller Wasm built by `bun run build-wasm`, then a faster parse.

- Valid input yields either a correct tree or one with `ERROR` or `MISSING` nodes, never an incorrect tree without them.
- Valid input yields a correct tree, except syntax that appears in none of the files `script/parse-examples` parses, other than the conformance tests of a language implementation (`examples/bash/tests`), and whose support grows the Wasm or slows the parse; drop such support and keep a `test/corpus` case asserting that the syntax yields `ERROR` or `MISSING` nodes.
- Any input parses without crashing or hanging, in time linear in its size.
- Invalid input need not yield `ERROR` or `MISSING` nodes. Do not add rules, conflicts, lexical states, or external-scanner state only to reject it, and remove existing ones that grow the Wasm or slow the parse.

The shape of the tree (node types, field names, and the trees that error recovery produces) may change whenever that serves the properties above; adapting to such changes is the responsibility of each user of this fork, so do not weigh effects on any user, but mark a commit that changes the shape as breaking (`!`) so it is released as a new major version. This fork ships no queries (highlights, locals, injections, tags); do not add them. Do not implement, fix, or test incremental parsing (edits, reuse of an old tree, or agreement between incremental and fresh parses), and delete an existing test of it instead of fixing it. Do not list incremental parsing, queries, or tree-shape stability as requirements in issues or PRs.
