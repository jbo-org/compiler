"""Interpreter regressions for structured control flow and typed FFI params."""
import subprocess
import sys

compiler = sys.argv[1]


def run(source, unlimited=True):
    args = [compiler, "--run"]
    if unlimited:
        args.append("--no-loop-limit")
    return subprocess.run(args + ["--eval", source], capture_output=True, text=True, timeout=30)


def check(source, expected, unlimited=True):
    result = run(source, unlimited)
    assert result.returncode == 0, result
    assert result.stdout.splitlines() == expected, (result.stdout, expected)


def reject(source, message, unlimited=True):
    result = run(source, unlimited)
    assert result.returncode != 0 and message in result.stderr, result


# User's two original reproducers, non-taken branches and zero iterations.
check("""
fancu .f(x) namcu gasnu
    ganai x < 0 gi
        x = x + 10.
    fanmo ganai.
    xruti x.
fanmo fancu.
.f(-3).
.f(5).
fancu .sum(n) namcu gasnu
    i = 0.
    s = 0.
    cabna i < n gasnu
        s = s + i.
        i = i + 1.
    fanmo cabna.
    xruti s.
fanmo fancu.
.sum(5).
.sum(0).
""", ["7", "5", "10", "0"])

# Mixed nested blocks, early return out of both loops and conditionals,
# dead branch that would divide by zero, and independent function frames.
check("""
fancu .search(n) namcu gasnu
    i = 0.
    ganai n < 0 gi
        xruti 1 / 0.
    fanmo ganai.
    cabna i < n gasnu
        j = 0.
        cabna j < 4 gasnu
            ganai i == 2 gi
                ganai j == 3 gi
                    xruti i * 10 + j.
                fanmo ganai.
            fanmo ganai.
            j = j + 1.
        fanmo cabna.
        i = i + 1.
    fanmo cabna.
    xruti -1.
fanmo fancu.
.search(5).
.search(2).
.search(5).
""", ["23", "-1", "23"])

# A fancu method shares the same local-frame control-flow executor.
check("""
fancu .delta sepi n pe f64 namcu gasnu
    result = 0.
    cabna result < n gasnu
        ganai result == 3 gi
            xruti sevzi + result.
        fanmo ganai.
        result = result + 1.
    fanmo cabna.
    xruti sevzi.
fanmo fancu.
gasnu .delta be 6 fi 10.
gasnu .delta be 0 fi 10.
""", ["13", "10"])

# The existing for-in path uses the same block executor, so an xruti
# inside a nested conditional exits the entire function.
check("""
fancu .make() jalge liste pe namcu gasnu
    xruti cnino liste pe namcu vasru 3.
fanmo fancu.
fancu .find sepi items du liste pe namcu jalge namcu gasnu
    ro el vi items gasnu
        ganai el >= 0 gi
            xruti el + 5.
        fanmo ganai.
    fanmo ro.
    xruti -1.
fanmo fancu.
nums = .make().
.find(nums).
""", ["5"])

# Loop cap is applied in bounded mode but not in --no-loop-limit mode.
long_loop = """
fancu .count(n) namcu gasnu
    i = 0.
    cabna i < n gasnu
        i = i + 1.
    fanmo cabna.
    xruti i.
fanmo fancu.
.count(100001).
"""
check(long_loop, ["100001"])
reject(long_loop, "loop iteration limit exceeded", unlimited=False)

# Printing is a runtime side effect, never emitted from an uncalled
# definition or a non-taken conditional; typed strings preserve payloads.
check("""
fancu .say sepi msg du str e flag du namcu jalge noda gasnu
    ganai flag > 0 gi
        cusku msg.
    fanmo ganai.
    xruti noda.
fanmo fancu.
fancu .unused() noda gasnu
    ganai 1 gi
        cusku "never".
    fanmo ganai.
fanmo fancu.
.say("skipped", 0).
.say("printed", 1).
""", ["printed"])

# Both declaration styles, pointer arguments, u64 pointer-derived handles,
# signed and unsigned 32-bit memory values, string values, and typed returns.
ffi_program = """
fancu .write sepi buf du ptr e off du u64 e value du i32 jalge noda gasnu
    ffi_write_i32(buf, off, value).
fanmo fancu.
fancu .read sepi buf du u64 e off du u64 jalge i32 gasnu
    xruti ffi_read_i32(buf, off).
fanmo fancu.
fancu .identity(buf du ptr) ptr gasnu
    xruti buf.
fanmo fancu.
fancu .echo sepi msg du str jalge str gasnu
    xruti msg.
fanmo fancu.
fancu .firstbyte sepi msg du str jalge i32 gasnu
    slot = ffi_alloc(16).
    ffi_write_str(slot, 0, msg).
    ptrval = ffi_read_ptr(slot, 0).
    byte = ffi_read_u8(ptrval, 0).
    ffi_free(slot).
    xruti byte.
fanmo fancu.
buf = ffi_alloc(8).
.write(buf, 4, -32).
.read(buf, 4).
u64 handle = .identity(buf).
.write(handle, 0, 123).
.read(handle, 0).
ffi_write_i32(handle, 4, 4294967295).
.read(handle, 4).
.echo("yeet").
.firstbyte("ABC").
ffi_free(handle).
"""
check(ffi_program, ["-32", "123", "-1", "yeet", "65"])

reject("""
fancu .bad(x) namcu gasnu
    ganai x > 0 gi
        xruti x.
    fanmo cabna.
    xruti 0.
fanmo fancu.
""", "mismatched function control-flow terminator")
reject("""
fancu .bad(x) namcu gasnu
    cabna x > 0 gasnu
        xruti x.
fanmo fancu.
""", "unclosed control-flow block")
reject("""
fancu .onlyptr sepi buf du ptr jalge noda gasnu
    xruti noda.
fanmo fancu.
.onlyptr("not a pointer").
""", "expected pointer argument")
reject("""
fancu .onlystr sepi val du str jalge str gasnu
    xruti val.
fanmo fancu.
.onlystr(42).
""", "expected string value")

print("fancu control-flow and typed-parameter regressions passed")
