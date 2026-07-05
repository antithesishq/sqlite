# Antithesis harness

This directory turns SQLite into an Antithesis system-under-test that exercises
the **WAL transaction-commit + checkpoint machinery** as a multi-process system,
and checks generic WAL correctness invariants.

## What's instrumented, and where

- **Reachability hooks live in the SQLite source** — `src/wal.c` contains
  `ANT_REACH("...")` markers at interesting WAL states (wrap/reset, checkpoint
  backfill entry, live-vs-snapshot divergence, full-drain truncate, nBackfill
  advance, frame overwrite, wal-index recovery, reader-mark-0, fresh-WAL header).
  They are guarded by `SQLITE_ENABLE_ANTITHESIS` and compile to **nothing** in an
  ordinary build.
- **Correctness properties + lifecycle** live in `workload.c` and are emitted via
  the **fallback SDK** (`antithesis_fallback.{c,h}`, JSONL to
  `$ANTITHESIS_OUTPUT_DIR/sdk.jsonl`) — there is no Antithesis C SDK. `ant_emit`
  is the single sink used by both the in-source hooks and the workload.
- **Coverage** uses `antithesis_instrumentation.h` + `-fsanitize-coverage` +
  `libvoidstar.so`

## Layout

- `Dockerfile` — builds the amalgamation **from the instrumented source** and
  compiles it with `-DSQLITE_ENABLE_ANTITHESIS -DSQLITE_DEBUG` + coverage.
- `config/docker-compose.yaml` — `sqlite-init` (one-shot) + `sqlite-a` /
  `sqlite-b` workers on a shared `dbdata` volume.
- `workload.c` — SQL-only commit + checkpoint stress + correctness checks.
- `antithesis_fallback.{c,h}`, `antithesis_instrumentation.h`, `libvoidstar.so`.
- `scratchbook/` — the focused WAL research (SUT analysis, 15-property catalog,
  topology, per-property evidence, and the 3.51.2 triage notes).

## Build / validate / run

```sh
# from the repo root
docker compose -f antithesis/config/docker-compose.yaml build
snouty validate antithesis/config
snouty launch --config antithesis/config --duration 15 --webhook basic_test \
  --source sqlite-wal --test-name sqlite-wal-3.51.2-instrumented \
  --description "..."
```

## Notes

- `SQLITE_DEBUG` is on: a violated internal SQLite invariant `abort()`s (exit
  134, core dumped) and surfaces as Antithesis's `No unexpected crashes`, on top
  of the workload's `integrity_check` / lost-write / monotonic checks.
- The workload only ever uses the SQLite SQL / public C API. The `src/wal.c`
  hooks are SUT-side instrumentation, not workload code.
