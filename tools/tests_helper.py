# pm_net leftovers (2026-12-18): python -I tools/tests_helper.py runtime\build\pm_net.exe
# Joiner helper in control mode, host helper in CLI mode (its game port unused). Uses UDP 28331 and TCP 28100.
# Pass: "1 RESULT ... exited" and "2 RESULT ... ERROR Port 28100". The 0.1.23 helper printed "STILL RUNNING" and
# "GO join 0" (it shared the port with the leftover listener).
import os, socket, subprocess, sys, time
exe = sys.argv[1]
env = dict(os.environ, PM_DIRECT_STUN="0", PM_DIRECT_UPNP="0")
UDP, GAME = 28331, 28100
def lines(sock, want, secs=15):
    sock.settimeout(0.5); buf = b""; seen = []; end = time.time() + secs
    while time.time() < end:
        try:
            d = sock.recv(4096)
        except socket.timeout:
            continue
        if not d: break
        buf += d
        while b"\n" in buf:
            l, buf = buf.split(b"\n", 1); l = l.decode(errors="replace").strip(); seen.append(l.split(" ")[0] + (" " + " ".join(l.split(" ")[1:3]) if l.startswith(("GO", "ERROR")) else ""))
            if l.startswith(want): return l, seen
    return None, seen
def join_flow(holder=None):
    host = subprocess.Popen([exe, "--direct-host", "2", "--direct-port", str(UDP), "--tag", "t", "--game-connect", "28155"], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ls = socket.socket(); ls.bind(("127.0.0.1", 0)); ls.listen(1)
    j = subprocess.Popen([exe, "--direct-control", str(ls.getsockname()[1])], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ctl, _ = ls.accept(); ls.close()
    ctl.sendall(b"TAG t\nDJOIN t 127.0.0.1:%d\n" % UDP)
    got, seen = lines(ctl, ("GO join", "ERROR Port"))
    return host, j, ctl, got, seen
def alive(p, secs):
    try: p.wait(secs); return False
    except subprocess.TimeoutExpired: return True
# 1: the match started, the game never connected, the owner closes the control link -> the helper must end
host, j, ctl, got, seen = join_flow()
print("1 started:", got, "| lines:", seen)
ctl.close()
stays = alive(j, 6)
print("1 RESULT helper after its owner closed:", "STILL RUNNING (leftover)" if stays else "exited")
for p in (j, host):
    if p.poll() is None: p.kill()
time.sleep(1)
# 2: a leftover listener (as the old helper made it: SO_REUSEADDR, 127.0.0.1) holds the game port -> the helper must report it
old = socket.socket(); old.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); old.bind(("127.0.0.1", GAME)); old.listen(1)
host, j, ctl, got, seen = join_flow()
print("2 RESULT with the port held:", got, "| lines:", seen)
ctl.close(); old.close()
for p in (j, host):
    if alive(p, 3): p.kill()
