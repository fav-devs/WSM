# wsm.toml fixtures

Read by `tests/wsm_wsmfile_tests.cpp`. Each `.toml` file states what the validator must say about it in comments:

- `# expect: ok` — no errors (warnings allowed unless listed).
- `# expect-error: LINE:COL text` — an error at that position whose message (or `path: message`) contains `text`.
- `# expect-warning: LINE:COL text` — the same for a warning.

`valid/` must produce no errors, `invalid/` at least one, and every listed diagnostic must appear. `layered/` holds files
that include each other (`user.toml` over `machine.toml`).
