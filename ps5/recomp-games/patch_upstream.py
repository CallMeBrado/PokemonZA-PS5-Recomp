# SPDX-License-Identifier: GPL-3.0-or-later
"""Small changes to the pinned switch2-recomp 0.2.0 lifter, applied to the extracted copy by ps5/builder/pipeline.py.

1. jumptables.resolve: a function listed in the game config's local_br_functions keeps its unresolved `br xN`
   inside itself (the lifter's dispatch over the function's own instructions) instead of classing them as
   indirect tail calls. Z-A's main 0x17c6eb0 is a threaded interpreter whose handlers `br` to each other.
2. The same functions also skip jump-table recovery (a table whose bound is inferred too small loses targets).
3. program.lift_module: setjmp return addresses become landing pads (guest longjmp support).

    python patch_upstream.py <switch2-recomp-0.2.0/recomp>
"""
import sys
from pathlib import Path

path = Path(sys.argv[1]) / "nxrecomp" / "jumptables.py"
text = path.read_text(encoding="utf-8")
old = """        else:
            try:
                if _is_tail_br(img, f, b):"""
new = """        else:
            if (s - img.base) in getattr(env.cfg, 'local_br_functions', {}).get(img.name, ()):
                continue                                 # stays a dispatch inside the function (patch_upstream.py)
            try:
                if _is_tail_br(img, f, b):"""
if new not in text:
    if text.count(old) != 1:
        sys.exit("patch_upstream: jumptables.resolve changed; update the patch")
    text = text.replace(old, new)
# 2. ... and its brs skip jump-table recovery too: Z-A's main 0x8a7890 indexes a byte table past the bound the
#    recovery infers (target 0x71008a799c was missing), so the whole-function dispatch is used instead.
old2 = """        try:
            tg = _jump_table(img, f, b)"""
new2 = """        if (s - img.base) in getattr(env.cfg, 'local_br_functions', {}).get(img.name, ()):
            continue                                     # whole-function dispatch (patch_upstream.py)
        try:
            tg = _jump_table(img, f, b)"""
if new2 not in text:
    if text.count(old2) != 1:
        sys.exit("patch_upstream: jumptables.resolve changed; update the patch")
    text = text.replace(old2, new2)
path.write_text(text, encoding="utf-8")

# 3. program.lift_module: the return address of every call to the `setjmp` import becomes a landing pad of its function,
#    entered through nx_catch_call. A guest longjmp then resumes there (the port's nx_catch_call / longjmp hook in
#    boot_budget.c): Z-A's main uses setjmp/longjmp (main 0x17ad900).
ppath = Path(sys.argv[1]) / "nxrecomp" / "program.py"
ptext = ppath.read_text(encoding="utf-8")
old3 = """    jumptables.resolve(env)
    starts = env.starts
"""
new3 = """    jumptables.resolve(env)
    starts = env.starts
    # setjmp return addresses are landing pads (patch_upstream.py)
    import bisect as _bisect
    _pads, _catchers = set(env.pads), set(env.catchers)
    for _i, _w in enumerate(img.words()):
        if (_w & 0xfc000000) != 0x94000000:
            continue
        _at = env.text_lo + 4 * _i
        _imm = _w & 0x03ffffff
        _target = _at + ((_imm - (1 << 26) if _imm & (1 << 25) else _imm) << 2)
        if env.plt_symbol(_target) not in ('setjmp', '_setjmp'):
            continue
        _k = _bisect.bisect_right(starts, _at) - 1
        if _k >= 0 and _at < env.ends.get(starts[_k], 0):
            _pads.add(_at + 4)
            _catchers.add(starts[_k])
    env.pads, env.catchers = sorted(_pads), _catchers
"""
if new3 not in ptext:
    if ptext.count(old3) != 1:
        sys.exit("patch_upstream: program.lift_module changed; update the patch")
    ppath.write_text(ptext.replace(old3, new3), encoding="utf-8")
print("patch_upstream: applied")
