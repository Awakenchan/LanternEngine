# SPDX-License-Identifier: GPL-3.0-or-later
import importlib.util
import os
import re
import shutil
import subprocess
import sys

ENGINE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SELECT = os.path.join(ENGINE, "tools", "gate_select.py")
failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
        print("FAIL: gate-select-test: " + what)


spec = importlib.util.spec_from_file_location("gate_select", SELECT)
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)

text = "\n".join([
    "core: @always tests/test_core.c src/*",
    "net: @always @protect tests/test_net.cpp gpu/bbnet/*",
    "fps: tests/test_fps.cpp",
    "jobs: @solo tests/test_jobs.cpp",
    "ui: /launcher/*",
    "spare: @always",
])
groups = gate.parse_groups(text)
names = [g[0] for g in groups]
check(names == ["core", "net", "fps", "jobs", "ui", "spare"], "parse order %s" % names)
marks = {g[0]: g[1] for g in groups}
check(marks["net"] == {"@always", "@protect"}, "net marks %s" % marks["net"])
check(marks["jobs"] == {"@solo"} and marks["ui"] == set(), "solo mark")
check(all(not r.endswith("@solo") and "@" not in os.path.basename(r) for g in groups for r in g[2]), "a mark was taken for a path")
check(dict((g[0], g[3]) for g in groups)["ui"] == ["launcher/*"], "rooted pattern")
files = {"core": {"engine/tests/test_core.c"}, "net": {"engine/tests/test_net.cpp"}, "fps": {"engine/tests/test_fps.cpp"},
         "jobs": {"engine/tests/test_jobs.cpp"}, "ui": set(), "spare": set()}


def pick(changed, tier):
    return gate.choose(groups, files, [("M", p) if isinstance(p, str) else p for p in changed], tier)


run, why = pick(["engine/tests/test_fps.cpp"], "fast")
check(run == ["core", "fps", "net", "spare"] and why is None, "fast on fps: %s %s" % (run, why))
run, why = pick(["engine/tests/test_fps.cpp"], "lane")
check(run == ["fps", "net"], "lane on fps: %s" % run)
run, why = pick([], "lane")
check(run == ["net"], "lane with no change runs only the protection groups: %s" % run)
run, why = pick(["engine/src/host.c"], "lane")
check(run == ["core", "net"], "lane runs an @always group whose inputs changed: %s" % run)
run, why = pick(["launcher/LanternLauncher/App.cs"], "lane")
check(run == ["net", "ui"], "lane on a launcher file: %s" % run)
run, why = pick(["notes/plan.md", "engine/README.md"], "lane")
check(run == ["net"], "inert files: %s" % run)
for whole in gate.WHOLE:
    run, why = pick([whole], "lane")
    check(run is None and whole in why, "lane on %s runs every group" % whole)
run, why = pick(["engine/gpu/new_file.cpp"], "lane")
check(run is None and "no group maps" in why, "an unmapped engine file runs every group in lane")
run, why = pick([("D", "engine/tests/test_fps.cpp")], "lane")
check(run is None and "deleted" in why, "a deleted engine file runs every group in lane")
check("engine/tools/test_groups.sh" in gate.WHOLE, "the group runner is not a whole-gate input")

run, why = gate.shard(groups, "ui  fps")
check(run == ["fps", "ui"] and why is None, "shard keeps the file order: %s" % run)
run, why = gate.shard(groups, "fps nosuch")
check(run is None and "nosuch" in why, "shard with an unknown name")

real_groups = gate.parse_groups(open(os.path.join(ENGINE, "tests", "gate-groups.txt"), encoding="utf-8").read())
real = {g[0]: g[1] for g in real_groups}
check(len(real) == len(real_groups), "gate-groups.txt names a group twice")
check("@protect" in real.get("server", set()) and "@always" in real.get("server", set()), "server is not @always @protect")
check({n for n, m in real.items() if "@protect" in m} == {"server"}, "protection groups are %s" % sorted(n for n, m in real.items() if "@protect" in m))
for name in ("main-jobs", "main-jobs-barrier", "ingame-jobs"):
    check("@solo" in real.get(name, set()), name + " is not @solo")
with open(os.path.join(ENGINE, "build.sh"), encoding="utf-8") as handle:
    build = handle.read()
listed = re.search(r"^    test_all=\(([^)]*)\)$", build, re.M)
check(listed is not None, "build.sh has no test_all list")
if listed:
    in_build = listed.group(1).split()
    for name in in_build:
        check(name in real, "build.sh group %s has no row in gate-groups.txt" % name)
        check(re.search(r"^    test_group_%s\(\) \{$" % re.escape(name.replace("-", "_")), build, re.M) is not None,
              "build.sh lists %s without its function" % name)
    for name in real:
        check(name in in_build or name == "build-only", "gate-groups.txt group %s is not run by build.sh" % name)

scratch = os.path.join(ENGINE, "out", "test-tmp", "gate-select-%d" % os.getpid())
try:
    os.makedirs(scratch)
except OSError as error:
    print("FAIL: gate-select-test: cannot make %s: %s" % (scratch, error))
    sys.exit(1)


def select(changed, **env):
    listed = os.path.join(scratch, "changed.txt")
    with open(listed, "w", encoding="utf-8") as handle:
        handle.write("".join(p + "\n" for p in changed))
    full = {k: v for k, v in os.environ.items() if k not in ("BB_GATE", "BB_GATE_GROUPS", "BB_GATE_BASE")}
    full.update({"BB_GATE_CHANGED": listed}, **env)
    done = subprocess.run([sys.executable, "-I", SELECT], capture_output=True, text=True, env=full)
    return done.returncode, done.stdout.split(), done.stderr


always = sorted(n for n, m in real.items() if "@always" in m)
fps_box = "/".join(["engine", "tests", "test_fps_box" + ".cpp"])
try:
    code, out, err = select([fps_box], BB_GATE="lane")
    check(code == 0 and out == ["fps-box", "server"], "lane on test_fps_box.cpp: %s %s" % (out, err.strip()))
    check("gate lane:" in err, "lane names its tier: " + err.strip())
    code, out, err = select([fps_box], BB_GATE="fast")
    check(code == 0 and out == sorted(set(always) | {"fps-box"}), "fast on test_fps_box.cpp: %s" % out)
    code, out, err = select(["engine/build.sh"], BB_GATE="lane")
    check(code == 0 and out == ["ALL"], "lane on build.sh: %s" % out)
    code, out, err = select([fps_box], BB_GATE="lane", BB_GATE_GROUPS="steps fps-box")
    check(code == 0 and out == ["fps-box", "steps"], "shard: %s %s" % (out, err.strip()))
    code, out, err = select([], BB_GATE_GROUPS="fps-box no-such-group")
    check(code == 2 and out == [] and "no-such-group" in err, "shard with an unknown group: %d %s" % (code, out))
finally:
    shutil.rmtree(scratch, ignore_errors=True)

if failures:
    print("gate-select-test: %d failed" % len(failures))
    sys.exit(1)
print("gate-select-test: fast, lane and shard selection, marks, and build.sh against gate-groups.txt hold")
