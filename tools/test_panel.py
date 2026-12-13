"""Exercise actual panel batch routines with mock ZBrush and worker calls (Python 3)."""
import ast
import operator as op
import re
from collections import defaultdict
from pathlib import Path

from zscript_lint import parse


SOURCE = Path(__file__).resolve().parents[1] / "src" / "zbrush" / "KMDecimate.txt"
script = SOURCE.read_text(encoding="ascii")
nodes = parse(re.sub(r"(?m)^\s*//.*$", "", script))
routines = {x["items"][1][0][1]: x["items"][2] for x in nodes
            if x["items"][0][0][1] == "RoutineDef"}


class LoopExit(Exception):
    pass


class Exit(Exception):
    pass


def arithmetic(node):
    """Only the numeric operations in kdRunBatch and kdWriteJob. Never execute script text."""
    if isinstance(node, ast.Constant):
        return node.value
    if isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.Not):
        return not arithmetic(node.operand)
    if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == "INT":
        return int(arithmetic(node.args[0]))
    if isinstance(node, ast.Compare) and len(node.ops) == 1:
        compare = {ast.Eq: op.eq, ast.NotEq: op.ne, ast.Lt: op.lt, ast.Gt: op.gt,
                   ast.GtE: op.ge, ast.LtE: op.le}
        return compare[type(node.ops[0])](arithmetic(node.left), arithmetic(node.comparators[0]))
    if isinstance(node, ast.BinOp):
        combine = {ast.Add: op.add, ast.Sub: op.sub, ast.Mult: op.mul, ast.Div: op.truediv, ast.BitAnd: op.and_}
        return combine[type(node.op)](arithmetic(node.left), arithmetic(node.right))
    if isinstance(node, ast.BoolOp):
        return (all if isinstance(node.op, ast.And) else any)(map(arithmetic, node.values))
    raise ValueError(ast.dump(node))


def simulate(show_all=False, total=20.5, weight=2, fail=None, cancel=None, invalid=False,
             repair=0, original=1, lod=0, surface=0):
    v = defaultdict(int, {"kdPro(0)": 2.5, "kdPro(5)": repair, "kdPro(6)": lod, "kdPro(2)": surface,
                          "kdPro(7)": total, "kdPro(8)": weight, "kdBAll": int(show_all), "kdSet(2)": original})
    selection = 1
    tools = list(range(11))
    statuses = [1, 0, 0, 0, 1, 4, 2, 0, 0, 5, 0]
    mem, jobs = {}, []

    def expr(tokens):
        if len(tokens) == 1 and isinstance(tokens[0], tuple) and tokens[0][0] == "str":
            return tokens[0][1]
        s = "".join(str(run(t)) if isinstance(t, dict) else t[1] for t in tokens)
        s = re.sub(r"kd\w+(?:\(\d+\))?", lambda name: str(v[name[0]]), s)
        s = s.replace("&&", " and ").replace("||", " or ")
        s = re.sub(r"!(?!=)", " not ", s).strip()
        return arithmetic(ast.parse(s, mode="eval").body)

    def commands(items):
        for n in items:
            run(n)

    def run(n):
        nonlocal selection
        head, *args = n["items"]
        cmd = head[0][1]
        key = args[0][0][1] if args and isinstance(args[0][0], tuple) else None
        if cmd == "LoopExit":
            raise LoopExit()
        if cmd == "Exit":
            raise Exit()
        if cmd == "If":
            if expr(args[0]):
                commands(args[1])
            elif len(args) > 2:
                commands(args[2])
        elif cmd == "Loop":
            for i in range(expr(args[0])):
                v[args[2][0][1]] = i
                try:
                    commands(args[1])
                except LoopExit:
                    break
        elif cmd == "RoutineCall":
            if key in ("kdWriteJob", "kdResetJob", "kdCheckOptions"):
                commands(routines[key])
            elif key in ("kdAnalyze", "kdRunOne"):
                assert (v["kdBStage"] == 1) == (key == "kdAnalyze")
                commands(routines["kdWriteJob"])
                stage, index, num, budget, ident, w = (v[f"kdJob({i})"] for i in range(22, 28))
                assert tools[selection] == selection
                jobs.append((selection, stage, index, num, budget, ident, w))
                v["kdOK"] = int((stage, index) not in (fail, cancel))
                v["kdCanc"] = int((stage, index) == cancel)
                if stage != 1 and original and v["kdOK"]:
                    tools.insert(selection + 1, "copy")
                    selection += 1
            elif key not in ("kdSaveJob", "kdEnsureDirs", "kdWords", "kdSyncUI", "kdTipOf", "kdText"):
                raise ValueError(key)
        elif cmd == "VarSet":
            v[key] = expr(args[1])
        elif cmd in ("IExists", "FileExists"):
            return 1
        elif cmd == "ZBrushInfo":
            return 341.717
        elif cmd == "SubToolGetCount":
            return len(tools)
        elif cmd == "SubToolGetActiveIndex":
            return selection
        elif cmd == "SubToolGetStatus":
            return statuses[expr(args[0])]
        elif cmd == "SubToolSelect":
            selection = expr(args[0])
            statuses[:] = [1] * len(statuses)  # selection must not change the frozen batch
        elif cmd == "MemDelete":
            mem.pop(key, None)
        elif cmd == "MVarDef":
            mem[key] = [expr(args[2])] * expr(args[1])
        elif cmd == "MemGetSize":
            return 4 * len(mem[key])
        elif cmd == "MVarSet":
            mem[key][expr(args[1])] = expr(args[2])
        elif cmd == "MVarGet":
            return mem[key][expr(args[1])]
        elif cmd == "StrMerge":
            return 0  # message formatting is not exercised
        elif cmd not in ("NoteBar", "Note"):
            raise ValueError(cmd)

    try:
        commands(routines["kdRunBatch"])
    except Exit:
        assert invalid and not jobs
    else:
        assert not invalid
    assert not mem
    selected = list(range(10, -1, -1)) if show_all else [9, 4, 1, 0]
    expected = []
    for step in ([1, 2] if total else [0]):
        for i, sel in enumerate(selected):
            expected.append((sel, step, i, len(selected), round(total * 10000), 3418,
                             weight if sel == 1 and total else 1))
            if (step, i) in (fail, cancel):
                break
        else:
            continue
        break
    if not invalid:
        assert jobs == expected, (jobs, expected)
    expected_copies = sum(stage != 1 and (stage, index) not in (fail, cancel)
                          for _, stage, index, *_ in jobs) if original else 0
    assert tools.count("copy") == expected_copies


if __name__ == "__main__":
    cases = {"visible": {}, "all": dict(show_all=True), "ordinary": dict(total=0),
             "in-place": dict(original=0), "analysis failure": dict(fail=(1, 2)),
             "apply failure": dict(fail=(2, 1)), "analysis cancel": dict(cancel=(1, 2)),
             "apply cancel": dict(cancel=(2, 1)), "repair guard": dict(invalid=True, repair=1, original=0),
             "LOD guard": dict(invalid=True, lod=2, surface=0.02)}
    for case, options in cases.items():
        simulate(**options)
        print("PASS panel", case)
