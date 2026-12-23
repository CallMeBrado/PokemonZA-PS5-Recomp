# SPDX-License-Identifier: GPL-3.0-or-later
"""Scratch registers of recompiled game code. The recompiler keeps every register in the Ctx, so the compiler must store each
one there before a call or a return although nobody looks at it any more. x8-x17 and v16-v31 hold nothing across a call: this
turns them into local variables, and the exclusive monitor too. What makes that safe is checked for every function:

- A callee may read some of them (x8: the address for a returned struct; parts of a function that were split off: anything).
  The caller stores exactly those before the call, and every function reads its first values from the Ctx.
- A function that reads one of them behind a call, without having set it, keeps that register in the Ctx, and so does
  everything the call may have got the value from."""
import re

XS, VS, MONITOR = range(8, 18), range(16, 32), 26
FUNCTION = re.compile(r"^(?:__attribute__\(\(noinline\)\) )?void ([fu])_([0-9a-f]+)\(Ctx \*__restrict c.*$", re.M)
FORWARDS = re.compile(r"\{ (?:nx_catch_call\(c, (u_[0-9a-f]+)\)|([fu]_[0-9a-f]+)\(c(?:, \w+)?\)|(host_import)\(c, .*\)); \}$")    # one-line functions
BIT = {**{("x", r): 1 << (r - 8) for r in XS}, **{("v", r): 1 << (r - 6) for r in VS}}
X8, ALL = BIT["x", 8], (1 << 27) - 1
INDIRECT = "indirect"

TOKEN = re.compile(
    r"\b(v_tbl|v_ldn|v_stn)\((c, [^;]*)\);"                                 # 1, 2: vector registers by number
    r"|(?:\b(\w+)\()?&c->v\[(\d+)\]([^;]*)"                                 # 3-5: by address, as the first argument or a later one
    r"|c->v\[(\d+)\](\.\w+\[\d+\])?( = )?"                                  # 6-8
    r"|c->x\[(\d+)\]( = | [+]= )?"                                          # 9, 10
    r"|goto (L_\w+)|\b(return)\b"                                           # 11, 12
    r"|\b(?:([fu]_[0-9a-f]+)|(call_indirect|host_import|nx_catch_call))\(c\b"  # 13, 14
    r"|(c->ex_addr = |\bldxp128\(c)|\b(stxp?\d+\(c)"                        # 15, 16
    r"|(;)")                                                                # 17
LABEL = re.compile(r"(L_\w+):")
REGISTER = re.compile(r"c->([xv])\[(\d+)\]")
# Helpers that write all of their first argument; the rest may keep a part of it or add to it.
WHOLE = {"vzero", "v_dup", "v_ext", "v_perm", "v_f1v", "v_addv", "v_shll", "v_frint", "v_fred"}
ARITHMETIC, ACCUMULATES = {"v_f3v", "v_f3e", "v_i3v"}, re.compile(r"_ML[AS]|_[A-Z]*AB?AL?\b")
RETURN = -1


class Unsupported(Exception):
    pass


class Node:
    __slots__ = ("use", "kill", "next", "call")

    def __init__(self):
        self.use = self.kill = 0
        self.next, self.call = [], None


def by_number(name, arguments):
    """(registers read, registers written) of the helpers that take register numbers"""
    n = [int(a) if a.strip().isdigit() else 0 for a in arguments.split(",")]
    if name == "v_tbl":                                  # c, rd, rn, len, rm, q, tbx
        return [(n[2] + i) & 31 for i in range(n[3])] + [n[4]] + [n[1]] * n[6], [n[1]]
    registers = [(n[2] + i) & 31 for i in range(n[3])]   # c, address, rt, n, size, q
    return (registers, []) if name == "v_stn" else ([], registers)


def nodes(rows):
    """The function's flow: a list of Nodes, the first one its entry. A node ends at a label, a jump or a call; a call has one
    follower, the code behind it. RETURN is where the function ends."""
    out, labels, jumps = [Node()], {}, []
    here, open_end, pads = out[0], True, False

    def begin(linked):
        nonlocal here, open_end
        if linked:
            here.next.append(len(out))
        here, open_end = Node(), True
        out.append(here)

    def use(kind, r):
        here.use |= BIT.get((kind, int(r)), 0) & ~here.kill

    for row in rows:
        if pads or "switch (rp)" in row:                 # landing pads: scratch registers hold nothing there
            pads = "default:" not in row
            continue
        label = LABEL.match(row)
        if label:
            begin(open_end)
            labels[label[1]] = len(out) - 1
        conditional = "if (" in row
        table = "switch (" in row or row.startswith("  case ") or row.startswith("  default:")
        pending = 0
        for m in TOKEN.finditer(row):
            if m[9]:
                if m[10] != " = ":
                    use("x", m[9])
                if m[10]:
                    pending |= BIT.get(("x", int(m[9])), 0)
            elif m[17]:
                here.kill |= pending
                pending = 0
            elif m[6]:
                if m[8] and not m[7]:
                    pending |= BIT.get(("v", int(m[6])), 0)
                else:
                    use("v", m[6])
            elif m[4]:
                name, rest = m[3] or "", m[5]
                for kind, other in REGISTER.findall(rest):
                    use(kind, other)
                if not (name in WHOLE or name in ARITHMETIC and not ACCUMULATES.search(rest)):
                    use("v", m[4])
                if name.startswith("v") and name not in ("vget", "vset"):
                    pending |= BIT.get(("v", int(m[4])), 0)
            elif m[1]:
                reads, writes = by_number(m[1], m[2])
                for r in reads:
                    use("v", r)
                for r in writes:
                    here.kill |= BIT.get(("v", r), 0)
            elif m[11]:
                jumps.append((len(out) - 1, m[11]))
                if not conditional and not table:
                    open_end = False
            elif m[12]:
                here.next.append(RETURN)
                if not conditional:
                    open_end = False
            elif m[13] or m[14]:
                if conditional:
                    raise Unsupported(f"a call in {row!r}")
                for kind, r in REGISTER.findall(row[m.end():row.index(";", m.end())]):
                    use(kind, r)
                if table:
                    begin(True)
                here.call = m[13] or INDIRECT
                begin(True)
            elif m[15]:
                here.kill |= 1 << MONITOR
            elif m[16]:
                here.use |= 1 << MONITOR & ~here.kill
        if conditional and pending or pads:
            raise Unsupported(f"{row!r}")
        if not open_end:
            begin(False)
    for at, name in jumps:
        out[at].next.append(labels[name])
    return out


def liveness(flow):
    """For each node the registers that are read from its start on before they are set. What is behind a call does not count."""
    live, changed = [0] * len(flow), True
    while changed:
        changed = False
        for i in range(len(flow) - 1, -1, -1):
            node, after = flow[i], 0
            if not node.call:
                for n in node.next:
                    if n != RETURN:
                        after |= live[n]
            value = node.use | after & ~node.kill
            if value != live[i]:
                live[i], changed = value, True
    return live


def analyse(rows):
    """(registers read from the caller, {callee: registers passed on to it untouched}, {callee: registers read behind it})"""
    flow = nodes(rows)
    live = liveness(flow)
    untouched, passed, work = [0] * len(flow), {}, [0]
    untouched[0] = ALL
    while work:
        i = work.pop()
        left = untouched[i] & ~flow[i].kill
        if flow[i].call:
            if left:
                passed[flow[i].call] = passed.get(flow[i].call, 0) | left
            continue
        for n in flow[i].next:
            if n != RETURN and left & ~untouched[n]:
                untouched[n] |= left
                work.append(n)
    behind = {}
    for node in flow:
        if node.call and live[node.next[0]]:
            behind[node.call] = behind.get(node.call, 0) | live[node.next[0]]
    return live[0], passed, behind


def leaves(rows, mask):
    """{callee: the registers of mask that may still hold what the callee left when the function returns}"""
    flow = nodes(rows)
    reach, changed = [0] * len(flow), True
    while changed:
        changed = False
        for i in range(len(flow) - 1, -1, -1):
            node, after = flow[i], 0
            if not node.call:
                for n in node.next:
                    after |= mask if n == RETURN else reach[n]
            value = after & ~node.kill
            if value != reach[i]:
                reach[i], changed = value, True
    out = {}
    for node in flow:
        if node.call and node.call != INDIRECT and reach[node.next[0]]:
            out[node.call] = out.get(node.call, 0) | reach[node.next[0]]
    return out


def functions(text):
    """(name, start of the body, its end, None) of every function. One-line functions have no body: (name, 0, 0, what they call)."""
    heads = list(FUNCTION.finditer(text))
    if text.count("\n  c->fn = ") != sum(head[0].endswith("{") for head in heads):
        raise Unsupported("a function that does not look like the others")
    for i, head in enumerate(heads):
        name = f"{head[1]}_{head[2]}"
        if head[0].endswith("{"):
            end = heads[i + 1].start() if i + 1 < len(heads) else len(text)
            yield name, head.end() + 1, text.rindex("\n}", head.end(), end) + 1, None
        elif not head[0].endswith(";"):                  # a declaration
            forwards = FORWARDS.search(head[0])
            if not forwards:
                raise Unsupported(f"{head[0]!r}")
            yield name, 0, 0, forwards[1] or forwards[2] or INDIRECT


def resolve(found, body_of):
    """found: {function: analyse()}. Returns ({function: registers it receives}, {function: registers to keep in the Ctx})."""
    callers, receives = {}, {name: entry for name, (entry, _, _) in found.items() if entry}
    for name, (_, passed, _) in found.items():
        for callee in passed:
            if callee != INDIRECT:
                if callee not in found:
                    raise Unsupported(f"{name} calls {callee}, which is nowhere")
                callers.setdefault(callee, []).append(name)
        if passed.get(INDIRECT, 0) & X8:
            receives[name] = receives.get(name, 0) | X8
    work = list(receives)
    while work:
        name = work.pop()
        for caller in callers.get(name, ()):
            new = found[caller][1][name] & receives[name] & ~receives.get(caller, 0)
            if new:
                receives[caller] = receives.get(caller, 0) | new
                work.append(caller)
    keep, returned, work = {}, {}, []

    def returns(name, mask):                             # a caller reads these registers of what name leaves
        new = mask & ~returned.get(name, 0)
        if new and name != INDIRECT:
            returned[name] = returned.get(name, 0) | new
            work.append((name, new))

    for name, (_, _, behind) in found.items():
        for callee, mask in behind.items():
            keep[name] = keep.get(name, 0) | mask
            returns(callee, mask)
    while work:
        name, mask = work.pop()
        rows = body_of(name)
        for callee, left in (leaves(rows, mask) if rows else found[name][1]).items():
            returns(callee, left & mask)
    for name, mask in returned.items():
        keep[name] = keep.get(name, 0) | mask
    return {name: receives.get(name, 0) for name in found}, keep


CALL = re.compile(r"\b(?:([fu]_[0-9a-f]+)|call_indirect|host_import|nx_catch_call)\(c\b")
NUMBERED = re.compile(r"\b(v_tbl|v_ldn|v_stn)\((c, [^;]*)\);")
STORE_EXCLUSIVE = re.compile(r"\b(stxp?\d+)\(c, ")
JUMP = re.compile(r"(?<=  \{ )call_indirect\(c, c->x\[(\d+)\]\); return; \}")


def jumps_onward(body):
    """Places of the jumps whose target was computed here, not loaded: to another part of this function, which goes on with its
    registers."""
    out = set()
    for m in JUMP.finditer(body):
        earlier = [line for line in body[:m.start()].rsplit("\n", 40)[1:] if f"c->x[{m[1]}] = " in line]
        if not earlier or "rd64(" not in earlier[-1]:
            out.add(m.start())
    return out


def rewrite(body, receives, keep):
    """The body of a function with its scratch registers as local variables. receives: {function: registers it reads}, of all
    functions; keep: registers that stay in the Ctx. The lines stay where they are."""
    local = {}
    used = {(kind, int(r)) for kind, r in REGISTER.findall(body)}
    used |= {("v", r) for m in NUMBERED.finditer(body) for r in sum(by_number(m[1], m[2]), [])}
    for kind, r in sorted(used):
        if BIT.get((kind, r), 0) & ~keep:
            local[kind, r] = f"nx{kind}{r}"
    onward = jumps_onward(body)

    def call(m):                                         # c->X: the Ctx itself, not to be replaced below
        mask = ALL if m.start() in onward else receives[m[1]] if m[1] else X8
        return "".join(f"c->{k.upper()}[{r}] = {name}, " for (k, r), name in local.items() if BIT[k, r] & mask) + m[0]

    def numbered(m):
        reads, writes = by_number(m[1], m[2])
        before = "".join(f"c->V[{r}] = nxv{r}; " for r in sorted(set(reads)) if ("v", r) in local)
        behind = "".join(f" nxv{r} = c->V[{r}];" for r in sorted(set(writes)) if ("v", r) in local)
        return f"{{ {before}{m[0]}{behind} }}" if before or behind else m[0]

    head = ""
    if local:
        body = NUMBERED.sub(numbered, CALL.sub(call, body))
        body = REGISTER.sub(lambda m: local.get((m[1], int(m[2])), m[0]), body)
        body = body.replace("c->X[", "c->x[").replace("c->V[", "c->v[")
        for kind, declared in ("x", "uint64_t"), ("v", "V128"):
            first = [f"{name} = c->{kind}[{r}]" for (k, r), name in local.items() if k == kind]
            head += f" {declared} {', '.join(first)};" if first else ""
    if not keep >> MONITOR & 1 and ("c->ex_" in body or STORE_EXCLUSIVE.search(body)):
        body = STORE_EXCLUSIVE.sub(r"nxu::\1(c, nxu_ex, ", body).replace("ldxp128(c, ", "nxu::ldxp128(nxu_ex, ")
        body = body.replace("c->ex_addr", "nxu_ex.addr").replace("c->ex_val", "nxu_ex.val")
        head += " nxu::Monitor nxu_ex{~0ull, 0, 0};"
    first = body.index("\n")
    return body[:first] + head + body[first:]
