# SPDX-License-Identifier: GPL-2.0-only
"""Instrument a disposable ACK tree after applying 0001..0004 or 0001..0005."""
from pathlib import Path
import sys

if len(sys.argv) != 3 or sys.argv[2] not in ("old", "fixed"):
    raise SystemExit("usage: install.py COMMON old|fixed")

source = Path(__file__).resolve().parent
sched = Path(sys.argv[1]) / "kernel/sched"
fixed = sys.argv[2] == "fixed"
names = ("attempts", "before", "leaves", "cleaned", "alone", "picks",
         "idle", "errors", "done")


def insert(text, anchor, extra):
    if text.count(anchor) != 1:
        raise SystemExit("unexpected ACK anchor: " + repr(anchor))
    return text.replace(anchor, anchor + extra)


core, header, debug = ((sched / name).read_text() for name in ("core.c", "sched.h", "debug.c"))
pick = "\tnext = pick_next_task(rq, prev, &rf);\n"
clear = "\tclear_tsk_need_resched(prev);\n"
if core.count(pick) != 1 or "drain_obs_before_pick" in core:
    raise SystemExit("expected one uninstrumented __schedule pick")
start = core.index(pick) + len(pick)
end = core.index(clear, start)
region = core[start:end]
if region.count("finish_delayed_before_stop(rq);") != int(fixed):
    raise SystemExit("selected variant does not match __schedule")
core = (core[:start] + "\tdrain_obs_before_pick(rq, prev, next);\n" + region +
        "\tdrain_obs_after_pick(rq, prev, next);\n" + core[end:])
core = insert(core, '#include "sched.h"\n', '''
#include <linux/delay.h>
static void drain_obs_before_pick(struct rq *, struct task_struct *, struct task_struct *);
static void drain_obs_after_pick(struct rq *, struct task_struct *, struct task_struct *);
''')
core += "\n#define DRAIN_OBS_FIXED %d\n" % fixed
core += "".join(f"atomic_t drain_obs_{k} = ATOMIC_INIT(0);\n" for k in names)
core += (source / "hooks.inc").read_text()
header = insert(header, "void finish_delayed_task_fair(struct rq *rq, struct task_struct *p);\n",
                "".join(f"extern atomic_t drain_obs_{k};\n" for k in names))
debug = insert(debug, "PN(se.vruntime);\n",
               "".join(f'\tSEQ_printf(m, "DRAIN_{k.upper()}=%d\\n", atomic_read(&drain_obs_{k}));\n'
                       for k in names))
for name, data in (("core.c", core), ("sched.h", header), ("debug.c", debug)):
    (sched / name).write_text(data)
print("QEMU only: installed stopper observer for", sys.argv[2])
