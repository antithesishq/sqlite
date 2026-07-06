/*
** antithesis_fallback.c — implementation of the minimal fallback SDK.
**
** Writes single-line JSON messages to $ANTITHESIS_OUTPUT_DIR/sdk.jsonl. If that
** env var is unset (e.g. plain local `docker compose up` outside Antithesis),
** every function is a no-op, so the workload runs identically in and out of
** Antithesis.
*/
#include "antithesis_fallback.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_fp = NULL;       /* cached handle to sdk.jsonl */
static int g_checked = 0;       /* have we tried to open it yet? */

/* Open sdk.jsonl once. Returns NULL when not running under Antithesis. */
static FILE *ant_file(void) {
  if (!g_checked) {
    const char *dir = getenv("ANTITHESIS_OUTPUT_DIR");
    g_checked = 1;
    if (dir && dir[0]) {
      char path[4096];
      snprintf(path, sizeof(path), "%s/sdk.jsonl", dir);
      g_fp = fopen(path, "a");
    }
  }
  return g_fp;
}

/* Append a JSON string value for s into buf (with surrounding quotes),
** escaping the characters JSON requires. Truncates safely if too long. */
static void json_str(char *buf, size_t cap, const char *s) {
  size_t n = 0;
  if (cap == 0) return;
  buf[n++] = '"';
  for (; s && *s && n + 8 < cap; s++) {
    unsigned char c = (unsigned char)*s;
    switch (c) {
      case '"':  buf[n++] = '\\'; buf[n++] = '"';  break;
      case '\\': buf[n++] = '\\'; buf[n++] = '\\'; break;
      case '\n': buf[n++] = '\\'; buf[n++] = 'n';  break;
      case '\r': buf[n++] = '\\'; buf[n++] = 'r';  break;
      case '\t': buf[n++] = '\\'; buf[n++] = 't';  break;
      default:
        if (c < 0x20) { n += (size_t)snprintf(buf + n, cap - n, "\\u%04x", c); }
        else { buf[n++] = (char)c; }
    }
  }
  if (n + 1 < cap) buf[n++] = '"';
  buf[n < cap ? n : cap - 1] = '\0';
}

static const char *display_type(const char *atype, int must_hit) {
  if (strcmp(atype, "reachability") == 0) return must_hit ? "Reachable" : "Unreachable";
  if (strcmp(atype, "always") == 0)       return must_hit ? "Always" : "AlwaysOrUnreachable";
  return "Sometimes";
}

void ant_emit(const char *assert_type, int must_hit, const char *message,
              int hit, int condition, const char *file, const char *func,
              int line) {
  FILE *fp;
  char jmsg[1024], jfile[1024], jfunc[256];
  pthread_mutex_lock(&g_lock);
  fp = ant_file();
  if (fp) {
    json_str(jmsg, sizeof(jmsg), message);
    json_str(jfile, sizeof(jfile), file ? file : "");
    json_str(jfunc, sizeof(jfunc), func ? func : "");
    fprintf(fp,
      "{\"antithesis_assert\":{"
      "\"hit\":%s,\"must_hit\":%s,"
      "\"assert_type\":\"%s\",\"display_type\":\"%s\","
      "\"message\":%s,\"condition\":%s,\"id\":%s,"
      "\"location\":{\"class\":\"sqlite-wal\",\"function\":%s,\"file\":%s,"
      "\"begin_line\":%d,\"begin_column\":0},"
      "\"details\":null}}\n",
      hit ? "true" : "false",
      must_hit ? "true" : "false",
      assert_type, display_type(assert_type, must_hit),
      jmsg, condition ? "true" : "false", jmsg,
      jfunc, jfile, line);
    fflush(fp);
  }
  pthread_mutex_unlock(&g_lock);
}

/*
** Startup catalog walk. The linker synthesizes __start_/__stop_ bracket
** symbols for the C-identifier-named "ant_catalog" section (GNU ld and lld,
** ELF); each ANT__ASSERT() call-site contributes one descriptor pointer. We
** declare every assertion (hit=0) exactly once so Antithesis knows the full
** set up front — including assertions whose call-sites are never reached.
**
** The bracket symbols are weak so linking still succeeds if no assertion is
** present in the binary (the section is then absent and both resolve to NULL).
*/
extern const struct ant_assertion *__start_ant_catalog[] __attribute__((weak));
extern const struct ant_assertion *__stop_ant_catalog[] __attribute__((weak));

void antithesis_init(void) {
  static int g_inited = 0;
  const struct ant_assertion **p;

  pthread_mutex_lock(&g_lock);
  if (g_inited) { pthread_mutex_unlock(&g_lock); return; }
  g_inited = 1;
  pthread_mutex_unlock(&g_lock);

  /* Emit outside the lock: ant_emit() takes g_lock itself. */
  if (!__start_ant_catalog) return;   /* no assertions linked in */
  for (p = __start_ant_catalog; p < __stop_ant_catalog; p++) {
    const struct ant_assertion *a = *p;
    ant_emit(a->assert_type, a->must_hit, a->message, 0, 0,
             a->file, a->func, a->line);
  }
}

void ant_setup_complete(void) {
  FILE *fp;
  pthread_mutex_lock(&g_lock);
  fp = ant_file();
  if (fp) {
    fputs("{\"antithesis_setup\":{\"status\":\"complete\",\"details\":null}}\n", fp);
    fflush(fp);
  }
  pthread_mutex_unlock(&g_lock);
}

void ant_event(const char *name, const char *json_details) {
  FILE *fp;
  char jname[256];
  pthread_mutex_lock(&g_lock);
  fp = ant_file();
  if (fp) {
    json_str(jname, sizeof(jname), name);
    fprintf(fp, "{%s:%s}\n", jname,
            (json_details && json_details[0]) ? json_details : "null");
    fflush(fp);
  }
  pthread_mutex_unlock(&g_lock);
}
