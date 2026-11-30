"""Check the native RADV submit policy with a waited precise report."""
from pathlib import Path
import argparse
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--source", type=Path, required=True)
args = parser.parse_args()
src = args.source.read_text()
start = src.index("static bool\nradv_ps5_should_dispatch(")
body = src[start:src.index("\n}\n", start) + 3]
takes_priority = "bool urgent_report" in body
call = "radv_ps5_should_dispatch(s, c, r, hold, now, parts" + (", urgent" if takes_priority else "") + ")"
fixture = "#include <stdint.h>\n#include <stdbool.h>\n#include <assert.h>\n" + body + r'''
#include <stddef.h>
#include <stdatomic.h>
#include <threads.h>
#include "submit-dispatch.h"

static unsigned order[3];
static unsigned submitted_count;
static atomic_bool first_can_return;

static void submit(void *opaque)
{
    const unsigned id = *(const unsigned *)opaque;
    if (id == 1)
        while (!atomic_load(&first_can_return))
            thrd_yield();
    assert(submitted_count < 3);
    order[submitted_count++] = id;
}

static bool run(uint64_t s, uint64_t c, uint64_t r, uint64_t hold, uint64_t now, unsigned parts, bool urgent)
{
    (void)urgent;
    return DECISION;
}
int main(void)
{
    assert(run(11, 9, 11, 0, 100, 1, false));  // Ordinary work retains async overlap.
    assert(!run(11, 9, 11, 0, 100, 1, true));   // Waited report, no older native call, low backlog.
    assert(run(11, 9, 10, 0, 100, 1, true));    // Earlier native call still queued.
    assert(run(11, 8, 11, 0, 100, 1, true));    // More than two older GPU batches.
    assert(run(11, 11, 11, 101, 100, 1, true)); // Slow AGC hold stays in force.
    assert(!run(11, 9, 10, 101, 100, 2, true)); // Multipart path unchanged.
    assert(!run(11, 12, 11, 0, 100, 1, false)); // No underflow on a fresh completion sample.

    struct submit_dispatch dispatcher = {0};
    unsigned jobs[] = {1, 2, 3};
    assert(submit_dispatch_start(&dispatcher, submit));
    submit_dispatch_publish(&dispatcher, &jobs[0]);
    assert(run(11, 9, 10, 0, 100, 1, true));
    submit_dispatch_wait_slot(&dispatcher);
    submit_dispatch_publish(&dispatcher, &jobs[1]);
    atomic_store(&first_can_return, true);
    submit_dispatch_wait(&dispatcher);
    assert(!run(12, 10, 12, 0, 100, 1, true));
    submit(&jobs[2]);
    submit_dispatch_stop(&dispatcher);
    assert(submitted_count == 3 && order[0] == 1 && order[1] == 2 && order[2] == 3);
    return 0;
}
'''.replace("DECISION", call)
with tempfile.TemporaryDirectory(prefix="rsx-urgent-") as tmp:
    path = Path(tmp)
    (path / "test.c").write_text(fixture)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread", "-I", str(args.source.resolve().parent),
                    "test.c", "-o", "test"], cwd=path, check=True)
    subprocess.run([path / "test"], check=True, timeout=15)
print("PASS urgent precise report avoids second handoff only with a drained native queue and low GPU backlog")
print("PASS older native work, congestion, slow native hold, multipart and ordinary policy preserved")
print("PASS queued predecessor, queued successor and direct report issue exactly once in order")
