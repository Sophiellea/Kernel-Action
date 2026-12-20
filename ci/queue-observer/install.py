# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
import sys

sched = Path(sys.argv[1]) / "kernel/sched"
source = Path(__file__).resolve().parent
counters = ["sleeps", "mismatch", "duplicate", "wrong_cpu", "visible"]

def add(path, key, text):
    data = path.read_text()
    assert data.count(key) == 1, key
    path.write_text(data.replace(key, key + text))

add(sched / 'sched.h', 'struct eevdf_entity {\n', '\tint observer_cpu;\n')
add(sched / 'sched.h', 'void finish_delayed_task_fair(struct rq *rq, struct task_struct *p);\n',
    ''.join(f'extern atomic_t observer_{key};\n' for key in counters) + 'extern int observer_ready;\n')
with (sched / 'core.c').open('a') as dst:
    dst.write((source / 'hooks.inc').read_text())
add(sched / 'debug.c', 'PN(se.vruntime);\n',
    '\tSEQ_printf(m, "OBS_READY=%d\\n", READ_ONCE(observer_ready));\n' +
    ''.join(f'\tSEQ_printf(m, "OBS_{key.upper()}=%d\\n", atomic_read(&observer_{key}));\n'
            for key in counters))
