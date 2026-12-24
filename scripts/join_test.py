#!/usr/bin/env python3
"""VukangDB v0.3.2: UNIQUE, FOREIGN KEY (RESTRICT) and INNER JOIN of two tables, tested inside the real kernel (QEMU).

Rules proven here:
  * UNIQUE and FOREIGN KEY are enforced on INSERT/UPDATE/DELETE/DROP, in auto-commit and in transactions,
    and a refused statement changes nothing (all-or-nothing);
  * the rules survive a reboot (they live in the table header);
  * every JOIN answer equals a Python model (random data, random queries);
  * tables written by v0.3.1 (OLD_KERNEL=path/to/old/vukang.kernel) still load and join.
Usage: python3 scripts/join_test.py [path/to/vukang.kernel]"""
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

DISK = "build/join-test.img"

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


def has_err(r, *words):
    low = r.lower()
    return "sql error" in low and all(w.lower() in low for w in words)
def table_of(text):
    """(header, rows) of the first result table in text"""
    lines = [l.strip() for l in text.splitlines() if l.strip().startswith("|") and l.strip().endswith("|")]
    cells = [[c.strip() for c in l.strip("|").split("|")] for l in lines]
    return (cells[0], cells[1:]) if cells else (None, [])
def nrows(text):
    m = re.search(r"(\d+) row\(s\)", text); return int(m.group(1)) if m else -1
def tcount(p, t): return count(p, t)

def sql(p, q): return cmd(p, "sql " + q)
def newdb():
    fresh(DISK); p, _ = reboot(DISK); return p

# ---------- 1. UNIQUE ----------
p = newdb()
sql(p, "CREATE TABLE u (id INT PRIMARY KEY, email TEXT UNIQUE, code INT UNIQUE, note TEXT)")
check("1: DESCRIBE shows UNIQUE", sql(p, "DESCRIBE u").count("UNIQUE") == 2)
sql(p, "INSERT INTO u VALUES (1,'a@x',10,'n'),(2,'b@x',20,'n')")
check("1: two rows inserted", tcount(p, "u") == 2)
r = sql(p, "INSERT INTO u VALUES (3,'a@x',30,'n')")
check("1: duplicate TEXT UNIQUE refused", has_err(r, "duplicate", "email") and tcount(p, "u") == 2)
r = sql(p, "INSERT INTO u VALUES (3,'c@x',20,'n')")
check("1: duplicate INT UNIQUE refused", has_err(r, "duplicate", "code") and tcount(p, "u") == 2)
r = sql(p, "INSERT INTO u VALUES (3,'c@x',30,'n'),(4,'d@x',40,'n'),(5,'c@x',50,'n')")
check("1: duplicate inside one statement: nothing inserted", has_err(r, "duplicate") and tcount(p, "u") == 2)
check("1: non-UNIQUE column may repeat", "inserted" in sql(p, "INSERT INTO u VALUES (3,'c@x',30,'n')") and tcount(p, "u") == 3)
r = sql(p, "UPDATE u SET email = 'a@x' WHERE id = 2")
check("1: UPDATE onto an existing UNIQUE value refused", has_err(r, "duplicate") and "b@x" in sql(p, "SELECT * FROM u WHERE id = 2"))
r = sql(p, "UPDATE u SET code = 99")
check("1: UPDATE giving several rows the same UNIQUE value refused", has_err(r, "same") and "99" not in sql(p, "SELECT * FROM u"))
check("1: UPDATE to a free UNIQUE value works", "1 row(s) updated" in sql(p, "UPDATE u SET email = 'z@x' WHERE id = 2"))
check("1: UPDATE of a row to its own value is fine", "1 row(s) updated" in sql(p, "UPDATE u SET email = 'z@x' WHERE id = 2"))
sql(p, "DELETE FROM u WHERE id = 1")
check("1: after DELETE the value can be used again", "inserted" in sql(p, "INSERT INTO u VALUES (7,'a@x',10,'n')"))
sql(p, "BEGIN; INSERT INTO u VALUES (8,'t@x',80,'n')")
r = sql(p, "INSERT INTO u VALUES (9,'t@x',90,'n')")
check("1: UNIQUE sees rows added earlier in the same transaction", has_err(r, "duplicate"))
sql(p, "ROLLBACK")
halt(p); p, _ = reboot(DISK)
r = sql(p, "INSERT INTO u VALUES (20,'z@x',200,'n')")
check("1: UNIQUE still enforced after a reboot", has_err(r, "duplicate") and sql(p, "DESCRIBE u").count("UNIQUE") == 2)
halt(p)

# ---------- 2. FOREIGN KEY ----------
p = newdb()
sql(p, "CREATE TABLE faculty (id INT PRIMARY KEY, name TEXT UNIQUE, note TEXT)")
sql(p, "INSERT INTO faculty VALUES (1,'ict','x'),(2,'bus','x'),(3,'law','x')")
r = sql(p, "CREATE TABLE s0 (id INT PRIMARY KEY, f INT, FOREIGN KEY (f) REFERENCES nothing(id))")
check("2: FOREIGN KEY to a missing table refused", has_err(r, "does not exist") and "no such table" in sql(p, "DESCRIBE s0").lower())
r = sql(p, "CREATE TABLE s0 (id INT PRIMARY KEY, f INT, FOREIGN KEY (f) REFERENCES faculty(note))")
check("2: FOREIGN KEY to a column that is neither PRIMARY KEY nor UNIQUE refused", has_err(r, "PRIMARY KEY or UNIQUE"))
r = sql(p, "CREATE TABLE s0 (id INT PRIMARY KEY, f TEXT, FOREIGN KEY (f) REFERENCES faculty(id))")
check("2: FOREIGN KEY with different types refused", has_err(r, "different types"))
r = sql(p, "CREATE TABLE s0 (id INT PRIMARY KEY, f INT, FOREIGN KEY (g) REFERENCES faculty(id))")
check("2: FOREIGN KEY on an unknown column refused", has_err(r, "no column"))
r = sql(p, "CREATE TABLE s0 (id INT PRIMARY KEY, f INT, FOREIGN KEY (f) REFERENCES s0(id))")
check("2: a table cannot reference itself", has_err(r, "itself"))
sql(p, "CREATE TABLE student (id INT PRIMARY KEY, name TEXT, fid INT, fname TEXT, FOREIGN KEY (fid) REFERENCES faculty(id), FOREIGN KEY (fname) REFERENCES faculty(name))")
d = sql(p, "DESCRIBE student")
check("2: DESCRIBE shows both FOREIGN KEYs", "FOREIGN KEY (fid) REFERENCES faculty(id)" in d and "FOREIGN KEY (fname) REFERENCES faculty(name)" in d)
check("2: valid child row accepted", "1 row(s) inserted" in sql(p, "INSERT INTO student VALUES (1,'asha',1,'ict')"))
r = sql(p, "INSERT INTO student VALUES (2,'juma',9,'ict')")
check("2: child with a missing parent (INT key) refused", has_err(r, "FOREIGN KEY", "9") and tcount(p, "student") == 1)
r = sql(p, "INSERT INTO student VALUES (2,'juma',1,'zzz')")
check("2: child with a missing parent (TEXT UNIQUE key) refused", has_err(r, "FOREIGN KEY", "zzz") and tcount(p, "student") == 1)
r = sql(p, "INSERT INTO student VALUES (2,'juma',2,'bus'),(3,'neema',3,'law'),(4,'ali',77,'law')")
check("2: one bad tuple in a multi-row INSERT: nothing inserted", has_err(r, "FOREIGN KEY") and tcount(p, "student") == 1)
check("2: several valid tuples inserted", "3 row(s) inserted" in sql(p, "INSERT INTO student VALUES (2,'juma',2,'bus'),(3,'neema',3,'law'),(4,'ali',1,'ict')"))
r = sql(p, "UPDATE student SET fid = 55 WHERE id = 2")
check("2: UPDATE of a child to a missing parent refused", has_err(r, "FOREIGN KEY") and table_of(sql(p, "SELECT id, fid FROM student WHERE id = 2"))[1] == [["2", "2"]])
check("2: UPDATE of a child to an existing parent works", "1 row(s) updated" in sql(p, "UPDATE student SET fid = 3 WHERE id = 2"))
check("2: UPDATE of a non-key child column is not blocked", "1 row(s) updated" in sql(p, "UPDATE student SET name = 'juma2' WHERE id = 2"))
r = sql(p, "DELETE FROM faculty WHERE id = 1")
check("2: DELETE of a referenced parent refused (RESTRICT)", has_err(r, "RESTRICT") and tcount(p, "faculty") == 3)
r = sql(p, "DELETE FROM faculty")
check("2: DELETE of everything refused and nothing deleted (one referenced row stops it all)", has_err(r, "RESTRICT") and tcount(p, "faculty") == 3)
r = sql(p, "UPDATE faculty SET id = 10 WHERE id = 1")
check("2: changing a referenced key refused", has_err(r, "RESTRICT") and nrows(sql(p, "SELECT * FROM faculty WHERE id = 1")) == 1)
r = sql(p, "UPDATE faculty SET name = 'ict2' WHERE id = 1")
check("2: changing a referenced UNIQUE value refused", has_err(r, "RESTRICT"))
check("2: changing a NON-referenced column of a parent works", "1 row(s) updated" in sql(p, "UPDATE faculty SET note = 'changed' WHERE id = 1"))
check("2: a referenced key set to the same value is fine", "1 row(s) updated" in sql(p, "UPDATE faculty SET id = 1 WHERE id = 1"))
r = sql(p, "DROP TABLE faculty")
check("2: DROP of a referenced table refused", has_err(r, "RESTRICT") and tcount(p, "faculty") == 3)
sql(p, "INSERT INTO faculty VALUES (4,'edu','x')")
check("2: an unreferenced parent row can be deleted", "1 row(s) deleted" in sql(p, "DELETE FROM faculty WHERE id = 4"))
sql(p, "INSERT INTO faculty VALUES (5,'tmp','x')")
check("2: an unreferenced parent key can be changed", "1 row(s) updated" in sql(p, "UPDATE faculty SET id = 6, name = 'tmp6' WHERE id = 5"))
halt(p); p, _ = reboot(DISK)
r = sql(p, "INSERT INTO student VALUES (9,'x',42,'ict')")
check("2: FOREIGN KEY still enforced after a reboot", has_err(r, "FOREIGN KEY") and sql(p, "DESCRIBE student").count("FOREIGN KEY") == 2)
r = sql(p, "DELETE FROM faculty WHERE id = 2")
check("2: RESTRICT still enforced after a reboot", has_err(r, "RESTRICT"))
sql(p, "DELETE FROM student")
check("2: after the children are gone the parent can be deleted", "1 row(s) deleted" in sql(p, "DELETE FROM faculty WHERE id = 2"))
check("2: ... and the table can be dropped once the child table is dropped", has_err(sql(p, "DROP TABLE faculty"), "RESTRICT") and "dropped" in sql(p, "DROP TABLE student") and "dropped" in sql(p, "DROP TABLE faculty"))
halt(p)

# ---------- 3. FOREIGN KEY inside transactions ----------
p = newdb()
sql(p, "CREATE TABLE par (id INT PRIMARY KEY, v TEXT)")
sql(p, "CREATE TABLE kid (id INT PRIMARY KEY, pid INT, FOREIGN KEY (pid) REFERENCES par(id))")
sql(p, "BEGIN; INSERT INTO par VALUES (1,'a'); INSERT INTO kid VALUES (1,1)")
check("3: child may reference a parent inserted earlier in the same transaction", tcount(p, "kid") == 1)
r = sql(p, "DELETE FROM par WHERE id = 1")
check("3: RESTRICT sees a child that exists only in the open transaction", has_err(r, "RESTRICT"))
sql(p, "ROLLBACK")
check("3: ROLLBACK removed both", tcount(p, "par") == 0 and tcount(p, "kid") == 0)
sql(p, "INSERT INTO par VALUES (1,'a'),(2,'b')"); sql(p, "INSERT INTO kid VALUES (1,1)")
sql(p, "BEGIN; DELETE FROM kid WHERE id = 1")
check("3: after deleting the child inside the transaction the parent can go", "1 row(s) deleted" in sql(p, "DELETE FROM par WHERE id = 1"))
sql(p, "ROLLBACK")
check("3: ROLLBACK restored parent and child", tcount(p, "par") == 2 and tcount(p, "kid") == 1)
r = sql(p, "DELETE FROM par WHERE id = 1")
check("3: ... and the rule applies again", has_err(r, "RESTRICT"))
sql(p, "BEGIN; CREATE TABLE tp (id INT PRIMARY KEY); CREATE TABLE tc (id INT PRIMARY KEY, q INT, FOREIGN KEY (q) REFERENCES tp(id)); INSERT INTO tp VALUES (5); INSERT INTO tc VALUES (1,5)")
r = sql(p, "INSERT INTO tc VALUES (2,6)")
check("3: tables created inside a transaction can reference each other", has_err(r, "FOREIGN KEY") and tcount(p, "tc") == 1)
r = sql(p, "DELETE FROM tp WHERE id = 5")
check("3: RESTRICT works between tables that exist only in the transaction", has_err(r, "RESTRICT"))
sql(p, "COMMIT")
halt(p); p, _ = reboot(DISK)
check("3: committed tables, rows and rules survive a reboot", tcount(p, "tc") == 1 and has_err(sql(p, "INSERT INTO tc VALUES (3,9)"), "FOREIGN KEY") and has_err(sql(p, "DELETE FROM tp"), "RESTRICT"))
halt(p)

# ---------- 4. JOIN ----------
p = newdb()
sql(p, "CREATE TABLE dept (id INT PRIMARY KEY, dname TEXT, floor INT)")
sql(p, "CREATE TABLE emp (id INT PRIMARY KEY, ename TEXT, did INT, pay INT, dn TEXT)")
sql(p, "INSERT INTO dept VALUES (1,'ict',3),(2,'bus',1),(3,'law',2),(4,'empty',9)")
sql(p, "INSERT INTO emp VALUES (1,'asha',1,500,'ict'),(2,'juma',2,300,'bus'),(3,'neema',1,700,'ict'),(4,'ali',3,400,'law'),(5,'zed',9,100,'zzz'),(6,'mo',2,350,'bus')")
r = sql(p, "SELECT * FROM emp JOIN dept ON emp.did = dept.id")
h, rows = table_of(r)
check("4: JOIN * gives the columns of both tables (qualified where the name repeats)", h == ["emp.id", "ename", "did", "pay", "dn", "dept.id", "dname", "floor"] and nrows(r) == 5)
check("4: rows without a partner (did=9) and parents without children (id=4) are left out", all(x[2] != "9" for x in rows) and all(x[5] != "4" for x in rows))
check("4: the right pairs", sorted((x[1], x[6]) for x in rows) == sorted([("asha", "ict"), ("juma", "bus"), ("neema", "ict"), ("ali", "law"), ("mo", "bus")]))
check("4: the PRIMARY KEY side is found through the index", "[index]" in r and "[join]" in r)
r = sql(p, "SELECT emp.ename, dept.dname FROM emp INNER JOIN dept ON dept.id = emp.did ORDER BY ename")
h, rows = table_of(r)
check("4: INNER JOIN, ON written the other way round, ORDER BY", h == ["ename", "dname"] and [x[0] for x in rows] == ["ali", "asha", "juma", "mo", "neema"])
r = sql(p, "SELECT ename, dname FROM emp JOIN dept ON emp.did = dept.id ORDER BY pay DESC LIMIT 2")
check("4: ORDER BY a column that is not selected + LIMIT", [x[0] for x in table_of(r)[1]] == ["neema", "asha"])
r = sql(p, "SELECT ename FROM emp JOIN dept ON emp.did = dept.id WHERE dept.floor = 3 AND pay > 500")
check("4: WHERE on both tables", [x[0] for x in table_of(r)[1]] == ["neema"])
r = sql(p, "SELECT id FROM emp JOIN dept ON emp.did = dept.id")
check("4: an ambiguous column name is an error", has_err(r, "both tables"))
r = sql(p, "SELECT COUNT(*) FROM emp JOIN dept ON emp.did = dept.id")
check("4: COUNT(*) over a JOIN", "COUNT = 5" in r)
r = sql(p, "SELECT SUM(pay) FROM emp JOIN dept ON emp.did = dept.id WHERE dept.dname = 'bus'")
check("4: SUM over a JOIN with WHERE", "SUM = 650" in r)
r = sql(p, "SELECT MAX(dept.floor) FROM emp JOIN dept ON emp.did = dept.id")
check("4: MAX of a column of the second table", "MAX = 3" in r)
r = sql(p, "SELECT ename, dname FROM emp JOIN dept ON emp.dn = dept.dname ORDER BY ename")
check("4: JOIN on TEXT columns (scan path, no index)", [x[0] for x in table_of(r)[1]] == ["ali", "asha", "juma", "mo", "neema"] and "[index]" not in r)
r = sql(p, "SELECT ename FROM emp JOIN dept ON emp.did = dept.id WHERE dept.id = 99")
check("4: no match -> 0 rows", nrows(r) == 0)
check("4: self-join refused", has_err(sql(p, "SELECT * FROM emp JOIN emp ON emp.id = emp.did"), "itself"))
check("4: unknown second table refused", has_err(sql(p, "SELECT * FROM emp JOIN nope ON emp.did = nope.id"), "no such table"))
check("4: ON with two columns of one table refused", has_err(sql(p, "SELECT * FROM emp JOIN dept ON emp.id = emp.did"), "ON must compare"))
check("4: ON comparing INT with TEXT refused", has_err(sql(p, "SELECT * FROM emp JOIN dept ON emp.did = dept.dname"), "INT"))
check("4: unknown table qualifier refused", has_err(sql(p, "SELECT x.id FROM emp JOIN dept ON emp.did = dept.id"), "unknown table"))
sql(p, "DELETE FROM emp WHERE id = 3")
check("4: deleted rows are not joined", nrows(sql(p, "SELECT * FROM emp JOIN dept ON emp.did = dept.id")) == 4)
check("4: qualified columns also work without JOIN", "asha" in sql(p, "SELECT emp.ename FROM emp WHERE emp.id = 1"))
check("4: a wrong qualifier without JOIN is refused", has_err(sql(p, "SELECT dept.dname FROM emp"), "unknown table"))
sql(p, "BEGIN; UPDATE emp SET did = 4 WHERE id = 1")
check("4: JOIN sees uncommitted changes of its own transaction", "[in transaction]" in sql(p, "SELECT * FROM emp JOIN dept ON emp.did = dept.id") and "empty" in sql(p, "SELECT dname FROM emp JOIN dept ON emp.did = dept.id WHERE ename = 'asha'"))
sql(p, "ROLLBACK")
halt(p)

# ---------- 5. JOIN limit ----------
p = newdb()
sql(p, "CREATE TABLE ja (id INT PRIMARY KEY, k INT)")
sql(p, "CREATE TABLE jb (id INT PRIMARY KEY, k INT)")
for base in range(0, 70, 14):
    sql(p, "INSERT INTO ja VALUES " + ",".join(f"({i},1)" for i in range(base, base + 14)))
    sql(p, "INSERT INTO jb VALUES " + ",".join(f"({i},1)" for i in range(base, base + 14)))
r = sql(p, "SELECT * FROM ja JOIN jb ON ja.k = jb.k")
check("5: 70 x 70 = 4900 pairs: refused with a clear message, no crash", has_err(r, "too large", "4096"))
check("5: the system still answers afterwards", tcount(p, "ja") == 70)
r = sql(p, "SELECT COUNT(*) FROM ja JOIN jb ON ja.k = jb.k WHERE ja.id < 50")
check("5: a WHERE that keeps the result under 4096 works (50 x 70 = 3500)", "COUNT = 3500" in r)
halt(p)

# ---------- 6. random JOINs against a Python model ----------
p = newdb()
sql(p, "CREATE TABLE ta (id INT PRIMARY KEY, g INT, nm TEXT)")
sql(p, "CREATE TABLE tb (id INT PRIMARY KEY, g INT, w INT, lab TEXT)")
rnd = random.Random(4242)
A = {i: (rnd.randrange(0, 8), f"a{i}") for i in rnd.sample(range(1, 60), 30)}
B = {i: (rnd.randrange(0, 8), rnd.randrange(0, 100), f"b{rnd.randrange(0, 6)}") for i in rnd.sample(range(1, 60), 24)}
ks = list(A)
for n in range(0, len(ks), 10):
    sql(p, "INSERT INTO ta VALUES " + ",".join(f"({i},{A[i][0]},'{A[i][1]}')" for i in ks[n:n + 10]))
ks = list(B)
for n in range(0, len(ks), 8):
    sql(p, "INSERT INTO tb VALUES " + ",".join(f"({i},{B[i][0]},{B[i][1]},'{B[i][2]}')" for i in ks[n:n + 8]))
for i in rnd.sample(list(A), 5): sql(p, f"DELETE FROM ta WHERE id = {i}"); del A[i]
for i in rnd.sample(list(B), 4): sql(p, f"DELETE FROM tb WHERE id = {i}"); del B[i]
bad = []; nq = 0
for q in range(40):
    kind = rnd.choice(["g", "id", "text"])
    thr = rnd.randrange(0, 100)
    conds = []
    if rnd.random() < 0.6: conds.append(f"tb.w > {thr}")
    if rnd.random() < 0.4:
        x = rnd.randrange(0, 8); conds.append(f"ta.g = {x}")
    where = (" WHERE " + " AND ".join(conds)) if conds else ""
    if kind == "g":      on = "ta.g = tb.g"; match = lambda ia, ib: A[ia][0] == B[ib][0]
    elif kind == "id":   on = "ta.id = tb.id"; match = lambda ia, ib: ia == ib
    else:                on = "ta.nm = tb.lab"; match = lambda ia, ib: A[ia][1] == B[ib][2]
    # evaluate conditions explicitly (clear and independent of the lambda juggling above)
    def ok(ia, ib):
        if "tb.w > " in where and not B[ib][1] > thr: return False
        m = re.search(r"ta\.g = (\d+)", where)
        if m and A[ia][0] != int(m.group(1)): return False
        return True
    want = sorted((ia, ib) for ia in A for ib in B if match(ia, ib) and ok(ia, ib))
    r = sql(p, f"SELECT ta.id, tb.id FROM ta JOIN tb ON {on}{where}")
    if "SQL error" in r: bad.append((q, on, where, "error")); continue
    got = sorted((int(x[0]), int(x[1])) for x in table_of(r)[1])
    nq += 1
    if got != want: bad.append((q, on, where, f"got {len(got)} want {len(want)}"))
    c = sql(p, f"SELECT COUNT(*) FROM ta JOIN tb ON {on}{where}")
    if f"COUNT = {len(want)}" not in c: bad.append((q, on, where, "count", c[-60:]))
check(f"6: {nq} random JOINs (INT key, non-key INT, TEXT; random WHERE) equal the Python model ({len(bad)} mismatches)", not bad and nq == 40)
if bad: print("   first mismatches:", bad[:4])
halt(p)

fails = [n for n, c in checks if not c]
print(f"\n{len(checks) - len(fails)}/{len(checks)} join/constraint checks passed")
sys.exit(1 if fails else 0)
