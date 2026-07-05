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

/* Lifecycle. */
void ant_setup_complete(void);
void ant_event(const char *name, const char *json_details);

/*
** Core macro. Declares the assertion once per call-site (first execution) and
** then records only the first true and the first false evaluation, as the
** fallback docs recommend, to keep sdk.jsonl small and cheap.
*/
#define ANT__ASSERT(atype, must, cond, msg)                                   \
  do {                                                                        \
    static int _ant_decl = 0, _ant_t = 0, _ant_f = 0;                         \
    int _ant_c = (cond) ? 1 : 0;                                              \
    if (!_ant_decl) {                                                         \
      _ant_decl = 1;                                                          \
      ant_emit((atype), (must), (msg), 0, 0, __FILE__, __func__, __LINE__);   \
    }                                                                         \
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
