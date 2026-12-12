# SPDX-License-Identifier: GPL-3.0-or-later
"""Small changes to the pinned switch2-recomp 0.2.0 lifter, applied to the extracted copy by ps5/builder/pipeline.py.

1. jumptables.resolve: a function listed in the game config's local_br_functions keeps its unresolved `br xN`
   inside itself (the lifter's dispatch over the function's own instructions) instead of classing them as
   indirect tail calls. Z-A's main 0x17c6eb0 is a threaded interpreter whose handlers `br` to each other.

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
    path.write_text(text.replace(old, new), encoding="utf-8")
print("patch_upstream: applied")
