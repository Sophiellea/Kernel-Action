# SPDX-License-Identifier: GPL-2.0-only
"""Add observations to a throwaway cf91700 tree, never a device build."""
from pathlib import Path
import subprocess
import sys

here = Path(__file__).resolve().parent
sched = Path(sys.argv[1]) / "kernel/sched"
common = here.parent / "queue-observer"
subprocess.run([sys.executable, str(common / "install.py"), sys.argv[1]], check=True)
files = {name: (sched / name).read_text() for name in ("core.c", "sched.h", "fair.c", "debug.c")}


def add(name, key, extra):
    if files[name].count(key) != 1:
        raise SystemExit("expected exactly one " + repr(key) + " in " + name)
    files[name] = files[name].replace(key, key + extra)


names = ["observer_early", "observer_move", "observer_stop", "observer_link",
         "observer_relink", "probe_attempts", "probe_callbacks", "probe_early",
         "probe_move", "probe_dest", "probe_stop", "probe_double", "probe_alone",
         "probe_errors", "probe_done"]
add("sched.h", "\tint observer_cpu;\n", "\tint trial_path;\n")
add("sched.h", "extern int observer_ready;\n",
    "".join(f"extern atomic_t {k};\n" for k in names))
add("debug.c", "PN(se.vruntime);\n",
    "".join(f'\tSEQ_printf(m, "{k.upper().replace("OBSERVER_", "OBS_")}=%d\\n", atomic_read(&{k}));\n'
            for k in names))
add("core.c", '#include "sched.h"\n',
    "#include <linux/delay.h>\n#include <linux/completion.h>\n#include <linux/kthread.h>\n")
add("core.c", "\t\t\tenqueue_task(rq, p, en_flags);\n", """\
			eevdf_state(&p->se)->trial_path = 1;
			atomic_inc(&observer_early);
			if (task_delayed(p) || list_empty(&p->se.group_node) ||
			    !hlist_unhashed(&eevdf_state(&p->se)->delayed_node))
				atomic_inc(&observer_link);
""")
add("core.c", "\t\t/* Both migration and affinity callers updated the source clock. */\n", """\
		eevdf_state(&p->se)->trial_path = 2;
		atomic_inc(&observer_move);
		if (!list_empty(&p->se.group_node) ||
		    hlist_unhashed(&eevdf_state(&p->se)->delayed_node) ||
		    eevdf_state(&p->se)->delayed_task != p)
			atomic_inc(&observer_link);
""")
add("fair.c", "\t\tstate = hlist_entry(head->first, struct eevdf_entity, delayed_node);\n", """\
		state->trial_path = 3;
		atomic_inc(&observer_stop);
""")
add("fair.c", "\tstate->delayed_task = task_of(se);\n", """\
	if (!hlist_unhashed(&state->delayed_node))
		atomic_inc(&observer_link);
	if (state->observer_cpu > 0 && task_on_rq_queued(task_of(se)) &&
	    READ_ONCE(task_of(se)->__state) && !task_current(rq, task_of(se)))
		atomic_inc(&observer_relink);
""")
add("fair.c", "\thlist_del_init(&state->delayed_node);\n", """\
	if (state->delayed_task != task_of(se))
		atomic_inc(&observer_link);
""")
files["core.c"] += "\n" + "".join(f"atomic_t {k} = ATOMIC_INIT(0);\n" for k in names)
files["core.c"] += (here / "trials.inc").read_text()
for name, contents in files.items():
    (sched / name).write_text(contents)
print("Installed QEMU-only early wake, affinity and stopper checks")
