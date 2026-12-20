#!/usr/bin/env python3
"""End-to-end tests: a mock Stratum V1 pool validates every share the miner
submits using an independent Python implementation of the header/merkle/hash
rules. Also exercises dev-fee window switching, GPU (OpenCL) and hybrid modes."""
import hashlib, json, os, random, socket, struct, subprocess, sys, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN, BIN_TEST = os.path.join(ROOT, "minerjmc"), os.path.join(ROOT, "minerjmc-test")
FEE_ADDR = "bc1q7u4zf6f6f8m8mtaje00gzdgkzapq7grr60vt6s"
DIFF = 0.0005

def sha256d(b): return hashlib.sha256(hashlib.sha256(b).digest()).digest()

class Pool(threading.Thread):
    def __init__(self, port, diff=DIFF, ignore_suggest=False):
        super().__init__(daemon=True)
        self.port, self.diff, self.ignore_suggest = port, diff, ignore_suggest
        self.srv = socket.socket(); self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(("127.0.0.1", port)); self.srv.listen(5)
        self.valid = self.invalid = self.connections = 0
        self.users, self.errors = [], []
        self.jobs_sent = 0; self.suggested = None
        self.lock = threading.Lock(); self.stop = False
    def run(self):
        self.srv.settimeout(0.3)
        while not self.stop:
            try: c, _ = self.srv.accept()
            except socket.timeout: continue
            with self.lock: self.connections += 1
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()
        self.srv.close()
    def new_job(self, n):
        r = random.Random(n)
        j = dict(id="job%d" % n, prev=r.randbytes(32).hex(), c1=r.randbytes(41).hex(), c2=r.randbytes(37).hex(),
                 branch=[r.randbytes(32).hex() for _ in range(r.randint(0, 5))], ver="20000000",
                 nbits="1d00ffff", ntime="%08x" % (int(time.time()) + n))
        return j
    def serve(self, c):
        f = c.makefile("rwb", buffering=0); jobs = {}; en1 = os.urandom(4); user = [None]
        def send(o): f.write((json.dumps(o) + "\n").encode())
        def push(n, clean):
            j = self.new_job(n); jobs[j["id"]] = j
            send({"id": None, "method": "mining.notify", "params": [j["id"], j["prev"], j["c1"], j["c2"], j["branch"], j["ver"], j["nbits"], j["ntime"], clean]})
            with self.lock: self.jobs_sent += 1
        try:
            n = 0; last_push = 0
            c.settimeout(0.2)
            buf = b""
            while not self.stop:
                try:
                    d = c.recv(4096)
                    if not d: return
                    buf += d
                except socket.timeout: pass
                except OSError: return
                if user[0] and time.time() - last_push > 1.5:
                    n += 1; push(n, n % 2 == 0); last_push = time.time()
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    m = json.loads(line)
                    if m["method"] == "mining.subscribe":
                        send({"id": m["id"], "result": [[["mining.set_difficulty", "d"], ["mining.notify", "n"]], en1.hex(), 4], "error": None})
                    elif m["method"] == "mining.authorize":
                        user[0] = m["params"][0]
                        with self.lock: self.users.append(user[0])
                        send({"id": m["id"], "result": True, "error": None})
                        send({"id": None, "method": "mining.set_difficulty", "params": [self.diff]})
                        n += 1; push(n, True); last_push = time.time()
                    elif m["method"] == "mining.suggest_difficulty":
                        self.suggested = float(m["params"][0])
                        if not self.ignore_suggest:        # some real pools keep their own (high) difficulty
                            self.diff = min(self.diff, float(m["params"][0]))
                            send({"id": None, "method": "mining.set_difficulty", "params": [self.diff]})
                    elif m["method"] == "mining.submit":
                        ok, why = self.check(jobs, en1, m["params"])
                        with self.lock:
                            if ok: self.valid += 1
                            else: self.invalid += 1; self.errors.append(why)
                        send({"id": m["id"], "result": ok, "error": None if ok else [23, why, None]})
        except (OSError, ValueError): pass
        finally: c.close()
    def check(self, jobs, en1, p):
        _, jid, en2, ntime, nonce = p
        j = jobs.get(jid)
        if not j: return False, "unknown job"
        if len(en2) != 8: return False, "bad extranonce2 size"
        if ntime != j["ntime"]: return False, "ntime mismatch"
        cb = bytes.fromhex(j["c1"]) + en1 + bytes.fromhex(en2) + bytes.fromhex(j["c2"])
        root = sha256d(cb)
        for b in j["branch"]: root = sha256d(root + bytes.fromhex(b))
        pv = bytes.fromhex(j["prev"]); prev = b"".join(pv[i:i+4][::-1] for i in range(0, 32, 4))
        hdr = bytes.fromhex(j["ver"])[::-1] + prev + root + bytes.fromhex(j["ntime"])[::-1] + bytes.fromhex(j["nbits"])[::-1] + struct.pack("<I", int(nonce, 16))
        val = int.from_bytes(sha256d(hdr), "little")
        target = int((0xffff << 208) / self.diff)
        return (val <= target), ("low difficulty share" if val > target else "")

def run(cmd, secs=None, wait_for=None):
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    out = []
    threading.Thread(target=lambda: [out.append(l) for l in p.stdout], daemon=True).start()
    t0 = time.time()
    while p.poll() is None and time.time() - t0 < (secs or 60):
        if wait_for and wait_for(): break
        time.sleep(0.1)
    if p.poll() is None: p.terminate()
    try: p.wait(10)
    except subprocess.TimeoutExpired: p.kill()
    time.sleep(0.2)
    return "".join(out)

fails = []
def check(name, cond, detail=""):
    print(("PASS  " if cond else "FAIL  ") + name + ("" if cond else "  -> " + str(detail)))
    if not cond: fails.append(name)

def test_cpu_shares():
    pool = Pool(13333, diff=0.004); pool.start()
    out = run([BIN, "-o", "stratum+tcp://127.0.0.1:13333", "-u", "testuser", "--cpu", "-t", "2", "--exit-after-accepted", "8"], 60)
    pool.stop = True
    check("cpu: miner exits after 8 accepted shares", "reached 8 accepted shares" in out, out[-600:])
    check("cpu: pool saw >= 8 valid shares, 0 invalid", pool.valid >= 8 and pool.invalid == 0, (pool.valid, pool.invalid, pool.errors[:3]))
    check("cpu: user name forwarded", pool.users and pool.users[0] == "testuser", pool.users)
    check("cpu: pool pushed several jobs and miner kept working", pool.jobs_sent >= 2, pool.jobs_sent)
    check("cpu: no fee traffic in short run", "developer fee window starts" not in out)

def test_suggest_diff():
    pool = Pool(13370, diff=50000.0); pool.start()          # a pool whose default difficulty is far too high
    out = run([BIN, "-o", "stratum+tcp://127.0.0.1:13370", "-u", "sd", "--cpu", "-t", "2", "--suggest-diff", "0.004", "--exit-after-accepted", "3"], 60)
    pool.stop = True; time.sleep(0.5)
    check("suggest-diff: miner lowers the pool difficulty and shares get accepted", pool.suggested == 0.004 and pool.valid >= 3 and pool.invalid == 0, (pool.suggested, pool.valid, pool.invalid, out[-300:]))

def test_algos():
    for algo in ("scalar", "avx2", "sha-ni"):
        if algo != "scalar" and algo not in subprocess.run([BIN, "--list-devices"], capture_output=True, text=True).stdout.replace("supported", "supported\n"): pass
        lst = subprocess.run([BIN, "--list-devices"], capture_output=True, text=True).stdout
        line = [l for l in lst.splitlines() if l.strip().startswith(algo + " ")]
        if not line or "supported" not in line[0] or line[0].strip().endswith("-"): print("SKIP  algo", algo, "(unsupported here)"); continue
        pool = Pool(13340); pool.diff = 0.00005 if algo == "scalar" else DIFF; pool.start()
        out = run([BIN, "-o", "stratum+tcp://127.0.0.1:13340", "-u", "u", "--cpu", "-t", "1", "--algo", algo, "--exit-after-accepted", "3"], 60)
        pool.stop = True; time.sleep(0.5)
        check("algo %s: valid shares accepted by independent verifier" % algo, pool.valid >= 3 and pool.invalid == 0, (pool.valid, pool.invalid, pool.errors[:3], out[-300:]))

def test_fee():
    user, fee = Pool(13335), Pool(13334); user.start(); fee.start()
    out = run([BIN_TEST, "-o", "stratum+tcp://127.0.0.1:13335", "-u", "someuser", "--cpu", "-t", "2"], 40,
              wait_for=lambda: user.connections >= 2 and fee.valid >= 1)
    user.stop = fee.stop = True
    check("fee: miner switched to fee pool", fee.connections >= 1, out[-800:])
    check("fee: fee session authorised with developer address", fee.users and fee.users[0] == FEE_ADDR, fee.users)
    check("fee: fee shares valid", fee.valid >= 1 and fee.invalid == 0, (fee.valid, fee.invalid, fee.errors[:3]))
    check("fee: miner returned to the user's pool afterwards", user.connections >= 2, user.connections)
    check("fee: window start/end announced in log", "developer fee window starts" in out and "window finished" in out)
    check("fee: user shares stayed valid", user.invalid == 0, user.errors[:3])
    check("fee: user name never sent to fee pool", "someuser" not in fee.users)

def test_gpu():
    probe = subprocess.run([BIN, "--selftest", "--gpu", "--cl-any-device", "--gpu-batch", "16"], capture_output=True, text=True)
    txt = probe.stdout + probe.stderr
    if "scan gpu" not in txt:
        print("SKIP  gpu/hybrid tests (no working OpenCL device here: %s)" % (txt.strip().splitlines() or ["none"])[-1][:120]); return
    check("gpu: OpenCL kernel passes known-answer test", probe.returncode == 0, txt[-300:])
    pool = Pool(13339, diff=0.004); pool.start()
    out = run([BIN, "-o", "stratum+tcp://127.0.0.1:13339", "-u", "tune", "--autotune", "--cl-any-device", "--gpu-batch", "18", "-t", "2", "--exit-after-accepted", "3"], 90)
    pool.stop = True; time.sleep(0.8)
    check("autotune: measures modes, picks one and mines valid shares", "autotune: cpu-only" in out and "autotune: using" in out and pool.valid >= 3 and pool.invalid == 0, (pool.valid, pool.invalid, out[-400:]))
    pool = Pool(13336); pool.start()
    out = run([BIN, "-o", "stratum+tcp://127.0.0.1:13336", "-u", "gpuuser", "--gpu", "--cl-any-device", "--gpu-batch", "18", "--exit-after-accepted", "3"], 60)
    pool.stop = True; time.sleep(0.8)
    check("gpu (OpenCL): valid shares", pool.valid >= 3 and pool.invalid == 0, (pool.valid, pool.invalid, pool.errors[:3], out[-400:]))
    pool = Pool(13337); pool.start()
    out = run([BIN, "-o", "stratum+tcp://127.0.0.1:13337", "-u", "hybrid", "--cpu", "--gpu", "--cl-any-device", "--gpu-batch", "18", "-t", "2", "--exit-after-accepted", "6"], 60)
    pool.stop = True; time.sleep(0.5)
    check("hybrid (CPU+GPU): valid shares", pool.valid >= 6 and pool.invalid == 0 and "CPU + GPU" in out, (pool.valid, pool.invalid, pool.errors[:3], out[-400:]))

def test_credited_rate():
    """the 'POOL credited' rate (accepted shares x difficulty) must agree with the computed SPEED"""
    import re
    pool = Pool(13341, diff=0.0005); pool.start()
    out = run([BIN, "-o", "stratum+tcp://127.0.0.1:13341", "-u", "cr", "--cpu", "-t", "2", "--no-color", "--suggest-diff", "0.0005"], 21,
              wait_for=lambda: False)
    pool.stop = True; time.sleep(0.3)
    sp = re.findall(r"SPEED\s+([\d.]+) MH/s", out); cr = re.findall(r"credited ~([\d.]+) MH/s", out)
    ok = bool(sp and cr) and 0.7 < float(cr[-1]) / float(sp[-1]) < 1.4
    check("credited rate: POOL line agrees with SPEED (within 30%)", ok, (sp[-2:], cr[-2:], out[-400:]))

def test_max_pool_diff():
    """a pool that ignores suggest_difficulty and keeps diff 8000: --max-pool-diff must exit with code 42;
    a pool that honours it must keep the miner running"""
    pool = Pool(13351, diff=8000, ignore_suggest=True); pool.start()
    t0 = time.time()
    p = subprocess.Popen([BIN, "-o", "stratum+tcp://127.0.0.1:13351", "-u", "md", "--cpu", "-t", "1", "--no-color", "--max-pool-diff", "1.5"],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try: rc = p.wait(timeout=60)
    except subprocess.TimeoutExpired: p.kill(); rc = None
    out = p.stdout.read(); pool.stop = True; time.sleep(0.3)
    check("max-pool-diff: exits with code 42 when the pool keeps a high difficulty", rc == 42, (rc, out[-400:]))
    check("max-pool-diff: decided within ~40 s", time.time() - t0 < 40, time.time() - t0)
    pool2 = Pool(13352, diff=8000); pool2.start()          # honours the request -> must NOT exit
    out2 = run([BIN, "-o", "stratum+tcp://127.0.0.1:13352", "-u", "md", "--cpu", "-t", "1", "--no-color", "--max-pool-diff", "1.5",
                "--suggest-diff", "0.001"], 36, wait_for=lambda: False)
    pool2.stop = True; time.sleep(0.3)
    check("max-pool-diff: pool that honours the request keeps running", "giving up on this pool" not in out2 and "SPEED" in out2, out2[-300:])

def test_reconnect():
    pool = Pool(13338); pool.start()
    p = subprocess.Popen([BIN, "-o", "stratum+tcp://127.0.0.1:13338", "-u", "r", "--cpu", "-t", "1"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(4); first = pool.connections
    pool.stop = True; time.sleep(1.2)
    pool2 = Pool(13338); pool2.start()
    t0 = time.time()
    while pool2.connections < 1 and time.time() - t0 < 20: time.sleep(0.2)
    p.terminate(); p.wait(10); pool2.stop = True
    check("reconnect: miner reconnects after pool restart", first >= 1 and pool2.connections >= 1, (first, pool2.connections))

if __name__ == "__main__":
    for b in (BIN, BIN_TEST):
        if not os.path.exists(b): sys.exit("missing %s - run make test-bin first" % b)
    test_cpu_shares(); test_suggest_diff(); test_algos(); test_fee(); test_gpu(); test_credited_rate(); test_max_pool_diff(); test_reconnect()
    print("\n%d failed" % len(fails) if fails else "\nALL E2E TESTS PASSED")
    sys.exit(1 if fails else 0)
