## Project Information

- Name: `@willbooster/tree-sitter-bash`
- Description: Bash grammar for tree-sitter
- Package Manager: bun
- This codebase is yours: how it's built is your call, and you'll keep building on it; what it's for is set by the requester.

## General Instructions

- If on `main`, create a new branch; otherwise work on the current branch.
- Run `git` commands one at a time to avoid `index.lock` conflicts.
- Write every artifact in English, except text whose language is part of what the code handles (e.g., UI strings, test inputs).
- Write a test only when explicitly requested, or when a behavior is likely to regress, its breakage would harm data integrity, security, billing, or what the project exists to do (as the `README.md` front matter's `purpose` and `goals` state, when present), and no existing automatic check (type checking, linting, an existing test or CI check) would catch the breakage. Never add a test that merely restates a mapping from conditions to constant outputs (it fails only on intentional edits), that asserts appearance (screenshot comparisons, styles, classes, layout, decorative wording), which changes with every redesign, or that only confirms an external fact (a library's behavior, whether a version fixes an issue); verify those once manually. When an existing test you touch or see fail is one of these, delete it, or only its offending assertions, instead of updating it.
- Test externally observable behavior (e.g., emitted files, CLI output, content users read or operate on screen) at the system boundary, not implementation details: do not mirror production logic, assert that a branch is taken, or feed hand-assembled internal objects to internal functions.
- Prefer actual API calls over mocks, unless actual calls are impractical, have unintended side effects, or mocks are explicitly requested.
- Ensure tests are idempotent and independent (e.g., reset persistent data) so they can run repeatedly or in parallel.
- Avoid fixed waits in E2E tests; wait for conditions instead.
- When fixing issues (including test failures), investigate the root cause first (e.g., via debug logs or screenshots) and fix it instead of applying workarounds.
- Before raising a concern, a conditional ("if X, ..."), or a question to the user, settle its premise yourself from the code, documentation, issues, and primary sources, and cite that evidence. Ask the user only about what those cannot settle (e.g., the requester's intent or business facts), stating what you checked.
- Use any tool available in the development environment, including CLIs already logged in (e.g., `railway`, `cf`). Ask the user only when you cannot proceed on your own (e.g., a login is required), and always before a hard-to-reverse action the user did not explicitly request on a deployed environment's resources you did not create in the task (e.g., deleting data, variables, volumes, or services).
- After making changes, run locally only `bun run verify` (type checking and linting; up to 10 minutes) and the relevant tests; leave the full suite (`bun run verify-full`; up to 1 hour) to the PR's CI, or run it locally if PR CI does not. Fix errors your change caused, including CI failures, and re-run until they pass. Report a failure that also occurs on the base branch or comes from infrastructure, with its evidence, instead of working around it.
  - Run relevant tests with `bun wb test test/unit/example.test.ts --grep 'case name'` (omit `--grep` for the whole file). `bun wb verify --full <test-path> --grep 'case name'` combines verification with selected tests.
  - Wait for it to finish without restarting it: prefer completion notifications, otherwise the longest permitted wait; no output does not mean it has stopped. If the displayed excerpt is insufficient, read the indicated log file before rerunning. If the environment kills long-running commands, run them detached with a saved log and exit status.
  - `verify` prints `code-gauge` violations without failing; follow the handling instructions printed after them.
- Once verified, commit and push to the current branch, and create a PR via `gh` if none exists for the branch, unless the user asked only for an investigation, an experiment, or a local change.
  - Use the Conventional Commits format.
  - End your commit message with a blank line followed by `Co-authored-by: WillBooster (AGENT_NAME) <agent@willbooster.com>`, replacing only `AGENT_NAME` with your agent name (e.g., `Claude Code`), the only AI attribution to add.
  - Create new commits instead of amending.
  - Base the PR body on `.github/pull_request_template.md` when creating or updating a PR, even when a skill or workflow supplies its own skeleton: keep the template's headings in order and follow its comments.
  - Start the body with `Close #<n>` only when the PR resolves an existing issue.
  - Take the Requirements section's requested lines from the requester's instructions in the requester's terms (the issue, the conversation that asked for the change). Never infer a requirement from the diff: when no issue, PR message, or conversation states the request, write `required: not recorded — ask the requester` as the only request-derived line (`required` lines for existing contracts may still be listed) and say so in Notes. Never drop or weaken a `required` line to fit what was implemented: when the diff does not satisfy one, keep it and say so in Notes.
  - When updating an existing Requirements section, never mark when a line was added (e.g., "(added)"), and with no instructions available, keep the requester-derived lines unchanged. When the current design cannot be understood without the change of direction, state it in one sentence in Notes. Write afresh a section that merely describes the implementation or holds only the template's placeholder or a `required: not recorded` line.
- When creating an issue, follow the closest template under `.github/ISSUE_TEMPLATE/` (none for a question or note that fits no template), title it with the Conventional Commits prefix that fits the change, and submit only the content below the template's front matter as the body.
- In explanatory text (commit messages, PR bodies, documentation, code comments, etc.) other than the PR body's Requirements section, the front matter of `README.md`, and files that record history by design (e.g., a changelog), describe only the current implementation: name only identifiers, features, and concepts you confirm exist in the final diff or the current codebase, and mention a past state only where needed to understand the current design or when explicitly asked. Delete or rewrite such documentation and comments that no longer match the current implementation, even in files you are not otherwise changing.
- Use heredoc for multi-line command input (e.g., `git commit -F -`, `gh pr create --body-file -`).
- Put temporary files in `.tmp`; use `/tmp` only for files that must live outside the repo.
- Before finishing, without asking, delete every temporary file, backup, and external resource (e.g., databases, deployed Workers, branches) you created during the task for experiments or verification, after recording findings worth keeping in your final response or a file you keep. Keep an item only when a next step the user requested needs it or it holds the only copy of pre-task data the task was not meant to discard (e.g., a backup a tool kept because restoring it conflicted), and then state in your final response why and the command that deletes it.
- `AGENTS.md` and `.gemini/styleguide.md` are generated by `wbfy`; edit agent instructions only in `AGENTS_EXTRA.md`, and the following only in the YAML front matter of `README.md`, from what the project's owners have stated, never inferred from the code: `purpose` (text: whose situation the project exists to change, and how), `goals` (list: the conditions under which the purpose is realized, highest priority first), `nonGoals` (list: what is deliberately left out), and `milestones` (list: the checkpoints on the way to the goals, each a capability to ship or a business result to reach that can be decided as reached or not, as a target without its current value, in the order to reach them). Each list holds at most five items. This repository is public: write there only what may be public.
- Tool versions (e.g., node) are pinned in `mise.toml`; run `mise install` after changing it and never install those tools globally instead.
- `bunfig.toml` uses Bun's isolated linker, so only declared dependencies resolve. If an import fails to resolve, declare that package in the `package.json` that imports it; never switch `linker` to `hoisted` or add to `publicHoistPattern` to work around it.

## Coding Style

- Use camelCase file names for JavaScript/TypeScript (PascalCase for React components).
- In code your change touches, eliminate redundancy without changing behavior.
- Design modules and directories with high cohesion and low coupling; split large modules when needed.
- Place calling functions above the functions they call (top-down order), including functions assigned to a const unless referenced during module evaluation; place other variable and type declarations above their usage.
- Comments and JSDoc: every reader has the source, so write one only when a plausible edit would break something without that knowledge and no type check, lint rule, or test would catch it; first encode the knowledge in code (a name, a type, an `assert`, a test) and comment only what cannot be encoded: an odd-looking workaround, a dependency on a fact outside the repository, or a rejected alternative and why. Put a contract of the declared symbol in JSDoc and line-specific knowledge in an inline comment. Delete comments that fail this test in files you touch. Exception: the exported API of a package published to npm may carry JSDoc describing what it does and how to call it, because its users read it without the source.
- Never explain how WillBooster's in-house tools (e.g., `wb`, `wbfy`) work in code comments or documents outside the tool's own package, except in instructions for AI agents (e.g., do not note that `PORT` is unset because `wb` picks a free port).
- If lint errors or warnings cannot be fixed, use ignore comments with reasons (e.g., `// oxlint-disable-next-line <rule> -- <reason>`).
- Prefer `undefined` over `null` unless required by APIs or libraries.
- Validate JavaScript objects (e.g., parsed JSON, API responses) with `zod` whenever possible instead of hand-written checks or type assertions.
- Read structured text (e.g., JSON, YAML, TOML, Markdown, HTML, shell scripts) with a built-in or well-established parser, never with regular expressions or character scanning over its syntax; to edit it while keeping comments and formatting, locate the affected nodes or insertion points with a parser that reports source ranges (or use its editing API) and patch only that text.
- Build prompts as a single template literal instead of `join()` on a pre-computable array of strings.
- Assume all environment variables are defined; if validation is needed, `assert` them at startup to fail fast.
- Assume local tools such as `git`, `gh`, and `ghq` are installed and authenticated.
- Ensure compatibility only with macOS and Linux; do not include Windows-specific code.

## Maintenance Scope

This fork maintains only full parsing, and keeps the parser small and fast. When these conflict, prefer, in order: the properties below, a smaller Wasm built by `bun run build-wasm`, then a faster parse. To measure the cost of a syntax feature, compare the same parser with and without that feature. Compare the built Wasm sizes. For parse time, compare medians from interleaved runs on the `script/parse-examples` files.

Judge syntax against the latest stable version of each supported language or dialect. Where versions conflict, use that version’s interpretation. Syntax valid only in older versions may yield `ERROR` or `MISSING` nodes. Do not add version-specific rules solely to preserve an older interpretation.

- Any input parses without crashing or hanging, in time linear in its size.
- Valid input never yields an incorrect tree without `ERROR` or `MISSING` nodes.
- Valid input in the files `script/parse-examples` parses yields a correct tree.
- Other valid input yields a correct tree by default. Consider dropping support for syntax only when it is absent from `script/parse-examples` and a search of real-world projects finds at most a handful that use it. Tests, conformance suites, documentation, and deliberately unusual fixtures do not establish real-world use. In the PR, record the search and explain why the measured savings justify the loss of coverage.
- Source that is valid only after expanding macros or another preprocessing step (e.g., a macro used as a loop head, a declaration, or an annotation) is not valid input under these rules. Add optional support for a common form when the improvement to parsing real-world code justifies the measured cost. List example files that fail because they need preprocessing in the known failures and explain them in the PR.
- Invalid input need not yield `ERROR` or `MISSING` nodes. Do not add rules, conflicts, lexical states, or external-scanner state only to reject it, and remove existing ones that grow the Wasm or slow the parse.
- Never add a test asserting that valid syntax yields `ERROR` or `MISSING` nodes, and delete existing ones.

`script/parse-examples` pins repositories that represent how the language is written in production: applications as well as libraries, and each major dialect or framework, not only test suites. When a common kind of real-world code is missing, add a repository for it. Choose only repositories under an OSI-approved license, pin each to a commit, and clone it at run time instead of committing it. Files committed under `examples/` as inputs to parser generation must also come from sources under an OSI-approved license, with each file's origin and license text kept beside it. Write `test/corpus` cases afresh as minimal reproductions instead of copying code from those repositories or any other third-party source.

The shape of the tree (node types, field names, and the trees that error recovery produces) may change whenever that serves the properties above; adapting to such changes is the responsibility of each user of this fork, so do not weigh effects on any user, but mark a commit that changes the shape as breaking (`!`) so it is released as a new major version. This fork ships no queries (highlights, locals, injections, tags); do not add them. Do not implement, fix, or test incremental parsing (edits, reuse of an old tree, or agreement between incremental and fresh parses), and delete an existing test of it instead of fixing it. Do not list incremental parsing, queries, or tree-shape stability as requirements in issues or PRs.
