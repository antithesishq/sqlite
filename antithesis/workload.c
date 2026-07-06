/*
** workload.c — SQLite WAL commit + checkpoint stress workload.
**
** Two copies of this binary run as separate processes (separate containers) over
** one shared database file on a shared volume, in WAL mode. Each process, purely
** through the SQLite SQL/public API, runs a continuous mix of:
**   - small write transactions (append a per-writer sequence row, bump a
**     per-writer counter, churn some rows to grow the WAL, record durable
**     progress), and
**   - WAL checkpoints (mostly PASSIVE, occasionally RESTART/TRUNCATE/FULL),
** while continuously checking generic WAL correctness invariants via Antithesis
** fallback-SDK assertions. It never calls SQLite internals.
**
** Subcommand `init <db>` creates the database in WAL mode + schema, then emits
** setup_complete and exits (used by the one-shot bootstrap container).
**
** This is the single translation unit that includes antithesis_instrumentation.h
** (coverage callbacks + libvoidstar loader), as the SDK requires.
*/
#include "antithesis_instrumentation.h"
#include "antithesis_fallback.h"
#include "sqlite3.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* Antithesis-controlled randomness: read the system random device so    */
/* Antithesis can steer control-flow decisions. (Content randomness uses */
/* SQL randomblob(), which need not be steered.)                         */
/* ------------------------------------------------------------------ */
static FILE *g_rand = NULL;
static uint32_t rnd_u32(void) {
  uint32_t v = 0;
  if (!g_rand) g_rand = fopen("/dev/urandom", "rb");
  if (!g_rand || fread(&v, sizeof(v), 1, g_rand) != 1) {
    /* Fallback so the binary still runs if /dev/urandom is unavailable. */
    v = (uint32_t)rand();
  }
  return v;
}
static uint32_t rnd_below(uint32_t n) { return n ? rnd_u32() % n : 0; }

/* ------------------------------------------------------------------ */
/* SQLite helpers                                                        */
/* ------------------------------------------------------------------ */
static void fail(const char *what, sqlite3 *db) {
  fprintf(stderr, "FATAL %s: %s\n", what, db ? sqlite3_errmsg(db) : "");
  exit(1);
}

/* Run SQL with no result rows. Returns the sqlite result code. */
static int run(sqlite3 *db, const char *sql) {
  char *err = NULL;
  int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
  if (err) sqlite3_free(err);
  return rc;
}

/* True for lock-contention codes we simply retry/skip on. */
static int is_busy(int rc) {
  rc &= 0xff;
  return rc == SQLITE_BUSY || rc == SQLITE_LOCKED;
}

/* Run a checkpoint and read back (busy,nLog,nCkpt) from the PRAGMA result. */
static int checkpoint(sqlite3 *db, const char *mode, int *busy, int *nLog, int *nCkpt) {
  char sql[64];
  sqlite3_stmt *st = NULL;
  int rc;
  snprintf(sql, sizeof(sql), "PRAGMA wal_checkpoint(%s);", mode);
  rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
  if (rc != SQLITE_OK) { if (st) sqlite3_finalize(st); return rc; }
  *busy = *nLog = *nCkpt = 0;
  if (sqlite3_step(st) == SQLITE_ROW) {
    *busy  = sqlite3_column_int(st, 0);
    *nLog  = sqlite3_column_int(st, 1);
    *nCkpt = sqlite3_column_int(st, 2);
  }
  sqlite3_finalize(st);
  return SQLITE_OK;
}

/* Single-int query (e.g. COUNT/MAX). Returns value, or -1 on error/no row. */
static long query_long(sqlite3 *db, const char *sql, int *ok) {
  sqlite3_stmt *st = NULL;
  long v = -1;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
  *ok = 0;
  if (rc == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
    v = (long)sqlite3_column_int64(st, 0);
    *ok = 1;
  }
  if (st) sqlite3_finalize(st);
  return v;
}

/* Wait until the init container has created the schema (belt-and-suspenders in
** addition to compose depends_on ordering). Returns when table t exists. */
static void wait_for_schema(sqlite3 *db) {
  int i;
  for (i = 0; i < 240; i++) {
    int ok;
    long n = query_long(db,
        "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='t';", &ok);
    if (ok && n == 1) return;
    usleep(500000);
  }
  fprintf(stderr, "warning: schema not present after wait; proceeding anyway\n");
}

/* PRAGMA integrity_check / quick_check: true iff the single row is "ok". */
static int integrity_ok(sqlite3 *db, const char *pragma, int *ran) {
  sqlite3_stmt *st = NULL;
  int ok = 0;
  *ran = 0;
  if (sqlite3_prepare_v2(db, pragma, -1, &st, NULL) == SQLITE_OK &&
      sqlite3_step(st) == SQLITE_ROW) {
    const unsigned char *txt = sqlite3_column_text(st, 0);
    *ran = 1;
    ok = (txt && strcmp((const char *)txt, "ok") == 0);
  }
  if (st) sqlite3_finalize(st);
  return ok;
}

/* ------------------------------------------------------------------ */
/* Bootstrap: create the WAL database + schema.                          */
/* ------------------------------------------------------------------ */
static int do_init(const char *path) {
  sqlite3 *db = NULL;
  if (sqlite3_open(path, &db) != SQLITE_OK) fail("open(init)", db);
  run(db, "PRAGMA page_size=4096;");
  if (run(db, "PRAGMA journal_mode=WAL;") != SQLITE_OK) fail("journal_mode=WAL", db);
  if (run(db,
      "BEGIN;"
      "CREATE TABLE IF NOT EXISTS t(id INTEGER PRIMARY KEY, writer INT, seq INT, blob BLOB);"
      "CREATE INDEX IF NOT EXISTS t_ws ON t(writer, seq);"
      "CREATE TABLE IF NOT EXISTS ctr(writer INT PRIMARY KEY, v INT);"
      "CREATE TABLE IF NOT EXISTS progress(writer INT PRIMARY KEY, committed_seq INT, v INT);"
      "CREATE TABLE IF NOT EXISTS churn(id INTEGER PRIMARY KEY, blob BLOB);"
      "INSERT OR IGNORE INTO ctr VALUES(0,0),(1,0);"
      "INSERT OR IGNORE INTO progress VALUES(0,0,0),(1,0,0);"
      "COMMIT;") != SQLITE_OK) fail("schema", db);
  /* Seed churn rows so writers have existing pages to dirty. */
  run(db,
      "WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM s WHERE i<300)"
      "INSERT INTO churn(blob) SELECT randomblob(400) FROM s;");
  /* Fully checkpoint the initial WAL so workers start from a clean drained WAL. */
  { int b, l, c; checkpoint(db, "TRUNCATE", &b, &l, &c); }
  sqlite3_close(db);
  fprintf(stderr, "init: created WAL database at %s\n", path);
  return 0;
}

/* ------------------------------------------------------------------ */
/* Workload loop                                                         */
/* ------------------------------------------------------------------ */
int main(int argc, char **argv) {
  const char *path;
  const char *wid_env;
  int W;
  sqlite3 *db = NULL;
  long committedSeq = 0, lastV = 0;
  int ok;
  unsigned long iter = 0;

  /* Declare the full assertion catalog up front — from both this workload and
  ** the in-source WAL hooks (both are in this binary) — so Antithesis can fail
  ** an assertion even if its call-site is never reached this run. */
  antithesis_init();

  /* Bootstrap property: a simple, guaranteed-to-run path proving the SDK works. */
  ANT_REACH("workload: process started");
  antithesis_load_libvoidstar();

  if (argc >= 2 && strcmp(argv[1], "init") == 0) {
    path = (argc >= 3) ? argv[2] : "/data/test.db";
    do_init(path);
    ant_setup_complete();          /* signal readiness once setup is fully done */
    return 0;
  }

  path = getenv("DB_PATH"); if (!path || !path[0]) path = "/data/test.db";
  wid_env = getenv("WRITER_ID");
  W = (wid_env && wid_env[0]) ? atoi(wid_env) : 0;

  if (sqlite3_open(path, &db) != SQLITE_OK) fail("open", db);
  wait_for_schema(db);
  run(db, "PRAGMA busy_timeout=2000;");
  run(db, "PRAGMA synchronous=NORMAL;");
  run(db, "PRAGMA wal_autocheckpoint=200;");
  run(db, "PRAGMA journal_mode=WAL;");   /* no-op if already WAL; confirms mode */

  /* Restart/recovery check: durable committed state must survive a restart. */
  {
    char q[128];
    long pSeq, pV, cnt, ctrv;
    int rok, integ;
    snprintf(q, sizeof(q), "SELECT committed_seq FROM progress WHERE writer=%d;", W);
    pSeq = query_long(db, q, &rok);
    snprintf(q, sizeof(q), "SELECT v FROM progress WHERE writer=%d;", W);
    pV = query_long(db, q, &rok);
    snprintf(q, sizeof(q), "SELECT COUNT(*) FROM t WHERE writer=%d;", W);
    cnt = query_long(db, q, &rok);
    snprintf(q, sizeof(q), "SELECT v FROM ctr WHERE writer=%d;", W);
    ctrv = query_long(db, q, &rok);
    integ = integrity_ok(db, "PRAGMA quick_check;", &rok);
    if (pSeq < 0) pSeq = 0;
    if (pV < 0) pV = 0;
    ANT_ALWAYS_OR_UNR(cnt >= pSeq && ctrv >= pV && integ,
        "recovery-preserves-committed: committed state survived process restart");
    committedSeq = pSeq;           /* resume from durable progress */
    lastV = pV;
  }

  for (;;) {
    uint32_t action = rnd_below(100);
    iter++;

    if (action < 70) {
      /* ---- write transaction ---------------------------------------- */
      char sql[512];
      long seq = committedSeq + 1;
      long v = lastV + 1;
      int sz = 64 + (int)rnd_below(1600);
      int c1 = 1 + (int)rnd_below(300);
      int c2 = 1 + (int)rnd_below(300);
      int c3 = 1 + (int)rnd_below(300);
      int rc;
      snprintf(sql, sizeof(sql),
        "BEGIN IMMEDIATE;"
        "INSERT INTO t(writer,seq,blob) VALUES(%d,%ld,randomblob(%d));"
        "UPDATE ctr SET v=%ld WHERE writer=%d;"
        "UPDATE churn SET blob=randomblob(%d) WHERE id IN (%d,%d,%d);"
        "UPDATE progress SET committed_seq=%ld, v=%ld WHERE writer=%d;"
        "COMMIT;",
        W, seq, sz, v, W, sz, c1, c2, c3, seq, v, W);
      rc = run(db, sql);
      if (rc == SQLITE_OK) {
        committedSeq = seq;
        lastV = v;
        /* read-your-writes: our own commit must be immediately visible. */
        {
          char q[128]; long got;
          snprintf(q, sizeof(q),
            "SELECT seq FROM t WHERE writer=%d AND seq=%ld;", W, seq);
          got = query_long(db, q, &ok);
          ANT_ALWAYS(ok && got == seq,
            "read-your-writes: committed row is immediately visible to its writer");
          snprintf(q, sizeof(q), "SELECT v FROM ctr WHERE writer=%d;", W);
          got = query_long(db, q, &ok);
          ANT_ALWAYS(ok && got == lastV,
            "read-your-writes: committed counter is immediately visible to its writer");
        }
      } else if (is_busy(rc)) {
        run(db, "ROLLBACK;");       /* harmless if no txn is open */
      } else {
        ANT_ALWAYS((rc & 0xff) != SQLITE_CORRUPT,
            "no-corruption: a write transaction never reports SQLITE_CORRUPT");
        run(db, "ROLLBACK;");
      }
    } else if (action < 90) {
      /* ---- checkpoint ---------------------------------------------- */
      const char *mode;
      int b, l, c, pick = (int)rnd_below(100);
      if (pick < 70) mode = "PASSIVE";
      else if (pick < 85) mode = "RESTART";
      else if (pick < 95) mode = "TRUNCATE";
      else mode = "FULL";
      if (checkpoint(db, mode, &b, &l, &c) == SQLITE_OK) {
        ANT_SOMETIMES(c > 0,
            "checkpoint-backfills-frames: a checkpoint copied >=1 frame to the db");
        ANT_SOMETIMES(l > 0 && c == l,
            "wal-fully-drained: a checkpoint drained the entire WAL");
        if (strcmp(mode, "PASSIVE") == 0) {
          ANT_SOMETIMES(b != 0 || (l > 0 && c < l),
            "passive-checkpoint-yields: a passive checkpoint backed off under contention");
        }
      }
    } else {
      /* ---- correctness sweep (throttled) --------------------------- */
      char q[128];
      long cnt, mx;
      int integ, ran;
      snprintf(q, sizeof(q), "SELECT COUNT(*) FROM t WHERE writer=%d;", W);
      cnt = query_long(db, q, &ok);
      snprintf(q, sizeof(q), "SELECT COALESCE(MAX(seq),0) FROM t WHERE writer=%d;", W);
      mx = query_long(db, q, &ok);
      ANT_ALWAYS(cnt == committedSeq && mx == committedSeq,
        "no-lost-committed-writes: all of this writer's committed rows are present with no gaps");
      snprintf(q, sizeof(q), "SELECT v FROM ctr WHERE writer=%d;", W);
      { long ctrv = query_long(db, q, &ok);
        ANT_ALWAYS(ok && ctrv >= lastV,
          "committed-counter-monotonic: this writer's committed counter never regresses"); }
      /* integrity_check is expensive; run it only on a fraction of sweeps. */
      if (rnd_below(4) == 0) {
        integ = integrity_ok(db, "PRAGMA integrity_check;", &ran);
        ANT_ALWAYS(!ran || integ,
          "integrity-check-clean: PRAGMA integrity_check returns ok");
      } else {
        integ = integrity_ok(db, "PRAGMA quick_check;", &ran);
        ANT_ALWAYS(!ran || integ,
          "integrity-check-clean: PRAGMA quick_check returns ok");
      }
    }

    /* Occasionally yield to widen cross-process interleavings in local runs;
    ** under Antithesis, scheduling is controlled directly. */
    if (rnd_below(8) == 0) usleep(rnd_below(500));
  }
  /* unreachable */
}
