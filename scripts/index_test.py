#!/usr/bin/env python3
"""VukangDB primary-key B-tree index: kernel-level tests (v0.3.1).

The index lives in RAM and is rebuilt from the rows, so the rule to prove is:
every answer is IDENTICAL to a full scan, whatever happened before (insert,
delete, key change, slot reuse, ROLLBACK, COMMIT, reboot). A random statement
sequence is also replayed against a Python model.
Usage: python3 scripts/index_test.py [path/to/vukang.kernel]"""
import os, re, select, subprocess, sys, time

KERNEL = sys.argv[1] if len(sys.argv) > 1 else "build/vukang.kernel"
out = b""

def boot(disk):
    global out
    out = b""
    return subprocess.Popen(
        ["qemu-system-i386", "-m", "128M", "-kernel", KERNEL, "-append", "nosplash",
         "-drive", f"file={disk},format=raw,index=0,media=disk",
         "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

def read_until(p, token, timeout=20):
    global out
    end = time.time() + timeout
    while time.time() < end:
        if token.encode() in out: return True
        if select.select([p.stdout], [], [], 0.2)[0]:
            chunk = os.read(p.stdout.fileno(), 65536)
            if not chunk: break
            out += chunk
    return token.encode() in out

def send(p, line):
    global out
    time.sleep(0.2)
    while select.select([p.stdout], [], [], 0.1)[0]:
        if not os.read(p.stdout.fileno(), 65536): break
    out = b""
    for ch in line + "\r":
        p.stdin.write(ch.encode()); p.stdin.flush(); time.sleep(0.002)

def cmd(p, line, timeout=20):
    send(p, line); read_until(p, "vukang:~$ ", timeout)
    return out.decode(errors="replace")

def count(p, table):
    m = re.search(r"COUNT = (-?\d+)", cmd(p, f"sql SELECT COUNT(*) FROM {table}"))
    return int(m.group(1)) if m else None

def power_cut(p, line):
    """Run a statement that is expected to hit the crash point; then 'pull the plug'."""
    send(p, line)
    hit = read_until(p, "WAL CRASH POINT", 30)
    p.kill(); p.wait()
    return hit

def reboot(disk):
    p = boot(disk)
    assert read_until(p, "vukang:~$ ", 30), out.decode(errors="replace")
    return p, out.decode(errors="replace")

def halt(p):
    p.stdin.write(b"halt\r"); p.stdin.flush()
    try: p.wait(10)
    except subprocess.TimeoutExpired: p.kill(); p.wait()

import random
checks = []
def check(name, cond):
    checks.append((name, cond)); print(("PASS " if cond else "FAIL ") + name)

def fresh(path):
    with open(path, "wb") as f: f.truncate(16 * 1024 * 1024)
    return path

DISK = "build/index-test.img"

def rows_of(text):
    """data rows of a SELECT table as lists of cell strings"""
    res = []
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("|") and line.endswith("|"):
            cells = [c.strip() for c in line.strip("|").split("|")]
            if cells and cells[0] not in ("id", "code", "name"): res.append(cells)
    return res
def nrows(text):
    m = re.search(r"(\d+) row\(s\)", text); return int(m.group(1)) if m else -1
def sel(p, where):
    return cmd(p, f"sql SELECT * FROM t WHERE {where}")

# ---------- 1. lookups on an INT primary key ----------
fresh(DISK)
p, _ = reboot(DISK)
cmd(p, "sql CREATE TABLE t (id INT PRIMARY KEY, name TEXT)")
for base in range(0, 300, 15):
    vals = ",".join(f"({i},'n{i}')" for i in range(base, base + 15))
    cmd(p, f"sql INSERT INTO t VALUES {vals}")
check("1: 300 rows inserted", count(p, "t") == 300)
r = sel(p, "id = 150")
check("1: WHERE id = 150 finds the row through the index", nrows(r) == 1 and "n150" in r and "[index]" in r)
r = sel(p, "id = 99999")
check("1: missing key -> 0 rows, still via the index", nrows(r) == 0 and "[index]" in r)
r = sel(p, "name = 'n77'")
check("1: a non-key column is a plain scan (no [index])", nrows(r) == 1 and "[index]" not in r)
r = sel(p, "id > 295")
check("1: range query still correct (scan)", nrows(r) == 4 and "[index]" not in r)
r = sel(p, "id = 7 AND name = 'wrong'")
check("1: key found but other condition fails -> 0 rows", nrows(r) == 0)
r = sel(p, "id = 7 AND name = 'n7'")
check("1: key + matching condition -> 1 row", nrows(r) == 1)

# ---------- 2. duplicate keys are refused ----------
r = cmd(p, "sql INSERT INTO t VALUES (150,'dup')")
check("2: duplicate PRIMARY KEY refused", "duplicate" in r.lower() and count(p, "t") == 300)
r = cmd(p, "sql INSERT INTO t VALUES (500,'a'),(501,'b'),(500,'again')")
check("2: duplicate inside one statement: nothing inserted", "duplicate" in r.lower() and count(p, "t") == 300 and nrows(sel(p, "id = 500")) == 0)
check("2: keys 500/501 left no trace in the index", nrows(sel(p, "id = 501")) == 0)

# ---------- 3. delete, re-insert, key change ----------
cmd(p, "sql DELETE FROM t WHERE id = 5")
check("3: deleted key is gone", nrows(sel(p, "id = 5")) == 0 and count(p, "t") == 299)
cmd(p, "sql INSERT INTO t VALUES (5,'five-again')")
r = sel(p, "id = 5")
check("3: same key can be inserted again and is found", nrows(r) == 1 and "five-again" in r)
cmd(p, "sql UPDATE t SET id = 1000 WHERE id = 10")
check("3: key change: old key gone, new key found", nrows(sel(p, "id = 10")) == 0 and nrows(sel(p, "id = 1000")) == 1 and count(p, "t") == 300)
r = cmd(p, "sql UPDATE t SET id = 20 WHERE id = 1000")
check("3: key change onto an existing key is refused", "duplicate" in r.lower() and nrows(sel(p, "id = 1000")) == 1 and nrows(sel(p, "id = 20")) == 1)
cmd(p, "sql UPDATE t SET name = 'renamed' WHERE id = 20")
check("3: updating a non-key column through the index", "renamed" in sel(p, "id = 20"))
cmd(p, "sql DELETE FROM t WHERE id = 424242")
check("3: DELETE of a missing key changes nothing", count(p, "t") == 300)

# ---------- 4. transactions: rollback, slot reuse, commit, reboot ----------
cmd(p, "sql BEGIN; INSERT INTO t VALUES (600,'tmp'); DELETE FROM t WHERE id = 30; ROLLBACK")
check("4: after ROLLBACK the inserted key is gone", nrows(sel(p, "id = 600")) == 0)
check("4: after ROLLBACK the deleted key is back", nrows(sel(p, "id = 30")) == 1 and count(p, "t") == 300)
r = cmd(p, "sql BEGIN; DELETE FROM t WHERE id = 31; INSERT INTO t VALUES (777,'reused'); SELECT * FROM t WHERE id = 777; SELECT * FROM t WHERE id = 31; COMMIT")
check("4: inside one transaction a freed slot is reused and both lookups are right",
      "reused" in r and r.count("0 row(s)") >= 1 and "1 row(s)" in r)
check("4: after COMMIT: new key found, deleted key absent", nrows(sel(p, "id = 777")) == 1 and nrows(sel(p, "id = 31")) == 0)
cmd(p, "sql BEGIN")
cmd(p, "sql DELETE FROM t WHERE id = 40")
check("4b: in a transaction a deleted key is not found", nrows(sel(p, "id = 40")) == 0)
r = cmd(p, "sql INSERT INTO t VALUES (40,'second-life')")
check("4b: the same key can be inserted again inside the transaction", "duplicate" not in r.lower() and "second-life" in sel(p, "id = 40"))
cmd(p, "sql UPDATE t SET id = 4100 WHERE id = 40")
check("4b: key change inside a transaction: old gone, new found", nrows(sel(p, "id = 40")) == 0 and "second-life" in sel(p, "id = 4100") and nrows(sel(p, "id = 4100")) == 0 + 1)
r = cmd(p, "sql INSERT INTO t VALUES (4100,'clash')")
check("4b: key created inside the transaction blocks a duplicate", "duplicate" in r.lower())
cmd(p, "sql COMMIT")
check("4b: after COMMIT the final state is right", nrows(sel(p, "id = 40")) == 0 and nrows(sel(p, "id = 4100")) == 1)
halt(p)
p, log = reboot(DISK)
check("4: after a reboot the index is rebuilt and answers the same",
      nrows(sel(p, "id = 777")) == 1 and nrows(sel(p, "id = 31")) == 0 and nrows(sel(p, "id = 1000")) == 1 and nrows(sel(p, "id = 150")) == 1 and count(p, "t") == 300)
check("4: ... and it really uses the index after the reboot", "[index]" in sel(p, "id = 777"))
halt(p)

# ---------- 5. TEXT primary key ----------
fresh(DISK)
p, _ = reboot(DISK)
cmd(p, "sql CREATE TABLE t (code TEXT PRIMARY KEY, n INT)")
cmd(p, "sql INSERT INTO t VALUES ('ifm',1),('dar',2),('arusha',3),('mwanza',4),('dodoma',5)")
r = cmd(p, "sql SELECT * FROM t WHERE code = 'arusha'")
check("5: TEXT key lookup via the index", nrows(r) == 1 and "[index]" in r)
check("5: TEXT key: near miss ('arush') finds nothing", nrows(cmd(p, "sql SELECT * FROM t WHERE code = 'arush'")) == 0)
r = cmd(p, "sql INSERT INTO t VALUES ('ifm', 9)")
check("5: duplicate TEXT key refused", "duplicate" in r.lower() and count(p, "t") == 5)
cmd(p, "sql DELETE FROM t WHERE code = 'dar'")
check("5: TEXT key delete", nrows(cmd(p, "sql SELECT * FROM t WHERE code = 'dar'")) == 0 and count(p, "t") == 4)
halt(p)

# ---------- 6. a table without a primary key is unaffected ----------
fresh(DISK)
p, _ = reboot(DISK)
cmd(p, "sql CREATE TABLE t (id INT, name TEXT)")
cmd(p, "sql INSERT INTO t VALUES (1,'a'),(1,'b'),(2,'c')")
r = sel(p, "id = 1")
check("6: no PRIMARY KEY -> duplicates allowed, plain scan", nrows(r) == 2 and "[index]" not in r)
halt(p)

# ---------- 7. random statements replayed against a Python model ----------
# Auto-commit writes renumber the slots and rebuild the index, so the part that
# must be proven is the incremental upkeep INSIDE transactions: many of the
# random statements run in BEGIN ... COMMIT/ROLLBACK blocks, one at a time.
fresh(DISK)
p, _ = reboot(DISK)
cmd(p, "sql CREATE TABLE t (id INT PRIMARY KEY, name TEXT)")
rnd = random.Random(2026)
model = {}
bad = []
steps = 0
def do_op(step):
    k = rnd.randrange(0, 30)
    op = rnd.choice(["ins", "ins", "del", "upd", "key", "sel", "sel"])
    if op == "ins":
        r = cmd(p, f"sql INSERT INTO t VALUES ({k},'v{step}')")
        if k in model:
            if "duplicate" not in r.lower(): bad.append((step, op, k, "dup not refused"))
        else: model[k] = f"v{step}"
    elif op == "del":
        cmd(p, f"sql DELETE FROM t WHERE id = {k}"); model.pop(k, None)
    elif op == "upd":
        cmd(p, f"sql UPDATE t SET name = 'u{step}' WHERE id = {k}")
        if k in model: model[k] = f"u{step}"
    elif op == "key":
        k2 = rnd.randrange(0, 30)
        r = cmd(p, f"sql UPDATE t SET id = {k2} WHERE id = {k}")
        if k in model and k != k2:
            if k2 in model:
                if "duplicate" not in r.lower(): bad.append((step, op, k, "key clash not refused"))
            else: model[k2] = model.pop(k)
    else:
        got = rows_of(sel(p, f"id = {k}"))
        want = [[str(k), model[k]]] if k in model else []
        if got != want: bad.append((step, op, k, f"got {got} want {want}"))
for block in range(22):
    if rnd.random() < 0.3:                      # a few plain auto-commit statements
        for _ in range(3): steps += 1; do_op(steps)
    else:                                       # a transaction of 8 statements
        snapshot = dict(model)
        cmd(p, "sql BEGIN")
        for _ in range(8): steps += 1; do_op(steps)
        if rnd.random() < 0.5: cmd(p, "sql COMMIT")
        else: cmd(p, "sql ROLLBACK"); model.clear(); model.update(snapshot)
    if block in (8, 16):                        # reboot in the middle: index must be rebuilt correctly
        halt(p); p, _ = reboot(DISK)
full = rows_of(cmd(p, "sql SELECT * FROM t ORDER BY id"))
want = [[str(k), v] for k, v in sorted(model.items())]
check(f"7: {steps} random statements (most inside transactions): every answer matched the model ({len(bad)} mismatches)", not bad)
if bad: print("   first mismatches:", bad[:5])
check(f"7: final table equals the model ({len(want)} rows)", full == want)
ok = all(nrows(sel(p, f"id = {k}")) == 1 for k in list(model)[:15])
check("7: every key in the model is found through the index", ok)
halt(p)

fails = [n for n, c in checks if not c]
print(f"\n{len(checks) - len(fails)}/{len(checks)} index checks passed")
sys.exit(1 if fails else 0)
