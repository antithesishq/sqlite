/*
** antithesis_fallback.h — minimal Antithesis "fallback SDK" for C.
**
** There is no Antithesis C SDK, so assertions and lifecycle signals are emitted
** as JSONL to $ANTITHESIS_OUTPUT_DIR/sdk.jsonl per
** https://antithesis.com/docs/reference/sdk/fallback/ .
**
** This header is included both by the SQLite amalgamation (to sprinkle
** reachability markers inside the WAL machinery) and by the workload driver.
** It contains only declarations + macros; the implementation is in
** antithesis_fallback.c. It intentionally pulls in NO other project headers so
** it is safe to include at the very top of sqlite3.c.
*/
#ifndef ANTITHESIS_FALLBACK_H
#define ANTITHESIS_FALLBACK_H

#ifdef __cplusplus
extern "C" {
#endif

/* Emit one assertion JSONL message.
**   assert_type : "always" | "sometimes" | "reachability"
**   must_hit    : 1 for Always/Sometimes/Reachable, 0 for AlwaysOrUnreachable/Unreachable
**   message     : unique, human-readable; also used as the assertion id
**   hit         : 0 for the startup declaration, 1 for a runtime evaluation
**   condition   : evaluated truth value (ignored/false for declarations)
*/
void ant_emit(const char *assert_type, int must_hit, const char *message,
              int hit, int condition, const char *file, const char *func,
              int line);

/*
** Startup catalog.
**
** Antithesis can only fail an assertion it already knows about, so every
** assertion must be *declared* (emitted with hit=0) at process startup —
** before any of them is evaluated and regardless of whether its call-site is
** ever reached. Otherwise an assertion whose call-site is never hit (e.g. a
** rare WAL state, or a Sometimes that never comes true) is invisible to
** Antithesis and can never be reported as unsatisfied.
**
** Each ANT__ASSERT() call-site registers a static descriptor pointer into the
** dedicated "ant_catalog" linker section (see struct ant_assertion below).
** antithesis_init() walks that section and declares every entry. Because both
** the in-source WAL hooks (sqlite3.c) and the workload live in the same final
** binary, one call covers the whole catalog. Call it once, early in main().
** It is idempotent.
*/
struct ant_assertion {
  const char *assert_type;
  int must_hit;
  const char *message;
  const char *file;
  const char *func;
  int line;
};

void antithesis_init(void);

/* Lifecycle. */
void ant_setup_complete(void);
void ant_event(const char *name, const char *json_details);

/*
** Core macro. Registers the assertion in the startup catalog (so it is
** declared up front by antithesis_init(), even if never reached) and then
** records only the first true and the first false evaluation at runtime, as
** the fallback docs recommend, to keep sdk.jsonl small and cheap.
*/
#define ANT__ASSERT(atype, must, cond, msg)                                   \
  do {                                                                        \
    static const struct ant_assertion _ant_desc =                             \
      { (atype), (must), (msg), __FILE__, __func__, __LINE__ };               \
    static const struct ant_assertion *_ant_reg                              \
      __attribute__((used, section("ant_catalog"))) = &_ant_desc;             \
    static int _ant_t = 0, _ant_f = 0;                                        \
    int _ant_c = (cond) ? 1 : 0;                                              \
    (void)_ant_reg;                                                           \
    if (_ant_c) {                                                             \
      if (!_ant_t) { _ant_t = 1;                                              \
        ant_emit((atype), (must), (msg), 1, 1, __FILE__, __func__, __LINE__); } \
    } else {                                                                  \
      if (!_ant_f) { _ant_f = 1;                                              \
        ant_emit((atype), (must), (msg), 1, 0, __FILE__, __func__, __LINE__); } \
    }                                                                         \
  } while (0)

/* Reachable: fires (condition true) whenever control reaches this point. */
#define ANT_REACH(msg)            ANT__ASSERT("reachability", 1, 1, (msg))
/* Always / AlwaysOrUnreachable. */
#define ANT_ALWAYS(cond, msg)     ANT__ASSERT("always", 1, (cond), (msg))
#define ANT_ALWAYS_OR_UNR(cond, msg) ANT__ASSERT("always", 0, (cond), (msg))
/* Sometimes: a meaningful condition that should become true at least once. */
#define ANT_SOMETIMES(cond, msg)  ANT__ASSERT("sometimes", 1, (cond), (msg))

#ifdef __cplusplus
}
#endif

#endif /* ANTITHESIS_FALLBACK_H */
