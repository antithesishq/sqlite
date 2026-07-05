# Antithesis SUT image
# Build context is the repository root (see antithesis/config/docker-compose.yaml).

# ---- build stage: generate amalgamation from source, then compile ----------
FROM debian:trixie-slim AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends clang tcl make gawk binutils \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . /src

# Generate sqlite3.c & sqlite3.h from the source tree.
RUN CC=clang ./configure >/dev/null && make sqlite3.c sqlite3.h >/dev/null

# Compile the instrumented amalgamation + workload + fallback SDK.
#   -DSQLITE_ENABLE_ANTITHESIS : activate the ANT_REACH() hooks
#   -DSQLITE_DEBUG             : activate SQLite's internal invariant asserts
#                               (a tripped assert aborts -> Antithesis crash)
#   -fsanitize-coverage        : coverage feedback + thread pausing
RUN clang -c -O1 -g -std=gnu11 -fsanitize-coverage=trace-pc-guard \
        -DSQLITE_THREADSAFE=1 -DSQLITE_DEBUG -DSQLITE_ENABLE_ANTITHESIS \
        -I/src -I/src/antithesis sqlite3.c -o sqlite3.o \
 && clang -c -O1 -g -std=gnu11 -fsanitize-coverage=trace-pc-guard \
        -I/src -I/src/antithesis antithesis/workload.c -o workload.o \
 && clang -c -O1 -g -std=gnu11 -fsanitize-coverage=trace-pc-guard \
        -I/src/antithesis antithesis/antithesis_fallback.c -o fallback.o \
 && clang -g sqlite3.o workload.o fallback.o -o sqlite-workload \
        -lpthread -ldl -lm -Wl,--build-id

# Fail the build if coverage instrumentation was not linked in.
RUN nm sqlite-workload | grep -q antithesis_load_libvoidstar

# ---- runtime stage ---------------------------------------------------------
FROM debian:trixie-slim AS runtime
COPY antithesis/libvoidstar.so /usr/lib/libvoidstar.so
COPY --from=build /src/sqlite-workload /usr/local/bin/sqlite-workload
# Antithesis extracts symbol files from /symbols (follows symlinks); the
# unstripped binary carries its own DWARF + build-id.
RUN mkdir -p /symbols /data \
 && ln -s /usr/local/bin/sqlite-workload /symbols/sqlite-workload
ENV NO_COLOR=1
ENTRYPOINT ["/usr/local/bin/sqlite-workload"]
