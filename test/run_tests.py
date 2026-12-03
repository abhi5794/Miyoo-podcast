#!/usr/bin/env python3
"""End-to-end test: the desktop build against a mock gpodder/MinusPod server."""
import json, os, shutil, socket, subprocess, sys, tempfile, time
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "build", "podcasts-host")
PORT = 8765
work = tempfile.mkdtemp(prefix="podcasts-test-")
failures = 0

def check(name, ok):
    global failures
    print(("PASS " if ok else "FAIL ") + name)
    failures += not ok

def start_mock(**extra):
    p = subprocess.Popen([sys.executable, f"{ROOT}/test/mock.py", work, str(PORT)],
                         env=dict(os.environ, **extra), stderr=open(f"{work}/mock.log", "a"))
    time.sleep(1)
    return p

def stop_mock(p):
    p.terminate(); p.wait()

def archive():
    with open(f"{work}/cloud.json") as f: s = json.load(f)
    return s, {e["guid"]: e["archived"] for e in s.get("miyoo_archive", [])}

def state():
    with open(f"{work}/data/state.json") as f: return json.load(f)

def run(script):
    with open(f"{work}/script", "w") as f: f.write(script)
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="disk",
               SDL_DISKAUDIOFILE=f"{work}/audio.raw", SDL_DISKAUDIODELAY="85", PP_SCRIPT="script")
    for k in ("http_proxy", "HTTP_PROXY", "all_proxy", "ALL_PROXY"): env.pop(k, None)
    p = subprocess.run([APP], cwd=work, env=env, capture_output=True, text=True, timeout=120)
    if p.returncode: print(p.stderr)
    check("app exits cleanly (no sanitizer errors)", p.returncode == 0)
    run.log = p.stderr
    info = {}
    for line in p.stderr.splitlines():
        if line.startswith("INFO "):
            parts = line.split()
            info[parts[1]] = dict(x.split("=", 1) for x in parts[2:] if "=" in x)
    return info

with socket.socket() as s:
    if s.connect_ex(("127.0.0.1", PORT)) == 0: sys.exit(f"port {PORT} is in use")
subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-f", "lavfi", "-i", "sine=frequency=440:duration=180",
                "-ac", "2", "-codec:a", "libmp3lame", "-q:a", "4", f"{work}/ep.mp3"], check=True)
shutil.copy(f"{ROOT}/assets/font.ttf", work)
with open(f"{work}/config.ini", "w") as f:
    f.write(f"server=http://127.0.0.1:{PORT}\nusername=abhi\npassword=p@ss word\n")
mock = start_mock()
try:
    i = run("wait 2500\nkey a\nkey a\nwait 7000\ninfo play\nkey r2\nwait 700\ninfo fwd\nkey l2\nwait 700\ninfo back\n"
            "key a\nwait 500\ninfo p1\nwait 1000\ninfo p2\nkey start\nkey b\n"
            "key b\nkey r1\nkey r1\nkey r1\nshot downloads.bmp\nkey y\nkey a\nwait 1000\n")
    pos = lambda k: float(i[k]["pos"])
    check("resumes at the synced position", 95 <= pos("play") < 110)
    check("skip forward", pos("fwd") - pos("play") > 25)
    check("skip back", 7 < pos("fwd") - pos("back") < 11)
    check("pause holds position", abs(pos("p1") - pos("p2")) < 0.2)
    actions = [a["action"] for a in json.load(open(f"{work}/uploaded.json"))]
    for a in ("download", "play", "delete"):
        check(f"'{a}' action uploaded", a in actions)
    check("download deleted from disk", not [f for f in os.listdir(f"{work}/downloads") if f.endswith(".mp3")])

    def fresh():
        shutil.rmtree(f"{work}/data", ignore_errors=True)
        shutil.rmtree(f"{work}/downloads", ignore_errors=True)

    # reopening shows the last episode, paused, at the same place
    fresh()
    run("wait 2500\nkey a\nkey a\nwait 6000\nkey a\nwait 500\ninfo left\n")
    left = float(run.log.split("INFO left ")[1].split("pos=")[1].split()[0])
    i = run("wait 2500\ninfo back\nshot restored.bmp\nkey a\nwait 2500\ninfo resumed\n")
    check("last episode restored paused", i["back"]["state"] == "3" and abs(float(i["back"]["pos"]) - left) < 2)
    check("A resumes it", i["resumed"]["state"] == "2" and float(i["resumed"]["pos"]) > left + 1)

    # a stopped server must not lose the choice; it uploads later
    stop_mock(mock)
    run("wait 1500\nkey start\nkey a\nwait 1000\n")  # Playing tab: add to Archive
    check("archived while offline", any(e["fav"] for f in state()["feeds"] for e in f["episodes"]))
    mock = start_mock()
    run("wait 5000\n")
    s, a = archive()
    check("Archive uploaded to the account", list(a.values()) == [1])
    check("other account settings preserved", s.get("public_profile") is True)

    # fresh install: the list comes back, even with an entry its feed no longer has
    s["miyoo_archive"].append({"podcast": s["miyoo_archive"][0]["podcast"], "guid": "g-old",
        "episode": f"http://127.0.0.1:{PORT}/episodes/show/old.mp3", "title": "Old gem",
        "archived": 1, "changed": 1700000000})
    with open(f"{work}/cloud.json", "w") as f: json.dump(s, f)
    fresh()
    run("wait 5000\nkey r1\nkey r1\nshot archive.bmp\n")
    favs = {e["guid"] for f in state()["feeds"] for e in f["episodes"] if e["fav"]}
    check("Archive restored on a fresh install", len(favs) == 2 and "g-old" in favs)

    # removal propagates and keeps entries untouched elsewhere
    run("wait 4000\nkey r1\nkey r1\nkey x\nkey down\nkey down\nkey down\nkey a\nwait 3000\n")
    _, a = archive()
    check("removal synced", sorted(a.values()) == [0, 1])

    # server without cloud storage: stays local and says so
    stop_mock(mock); fresh()
    os.remove(f"{work}/cloud.json")
    mock = start_mock(MOCK_NO_SETTINGS="1")
    run("wait 3000\nkey a\nkey x\nkey down\nkey down\nkey down\nkey a\nwait 3000\n")
    check("kept locally without cloud storage",
          "Archive kept on device only" in run.log and any(e["fav"] for f in state()["feeds"] for e in f["episodes"]))
    # ---- power saving ----
    stop_mock(mock); mock = start_mock()
    for n in ("requests.log",):
        if os.path.exists(f"{work}/{n}"): os.remove(f"{work}/{n}")
    fresh()
    fake, gov, clog, cstate = (f"{work}/{n}" for n in ("cpuclock", "governor", "cpuclock.log", "cpustate"))
    open(fake, "w").write('#!/bin/sh\necho "ARGS:$*" >> "$PP_CPULOG"\n'
                          'if [ -z "$1" ]; then echo 1200; else echo userspace > "$PP_GOVERNOR"; echo "$1"; fi\n')
    os.chmod(fake, 0o755)
    os.environ.update(PP_CPUCLOCK=fake, PP_GOVERNOR=gov, PP_CPULOG=clog, PP_CPUSTATE=cstate)
    def reset_cpu():
        open(gov, "w").write("ondemand\n")
        for p in (clog, cstate):
            if os.path.exists(p): os.remove(p)
    def calls(): return [l.strip() for l in open(clog)] if os.path.exists(clog) else []
    play = "wait 2500\nkey a\nkey a\nwait 6000\n"       # fresh library: open the show, play the first episode
    resume = "wait 2500\nkey a\nwait 6000\n"            # the app reopens on the last episode, paused

    reset_cpu()
    i = run(play + "screen off\nwait 7500\ninfo off\nscreen on\nwait 600\ninfo on\n")
    check("CPU lowered after a while with the screen off", i["off"]["state"] == "2" and i["off"]["cpu_low"] == "1")
    check("CPU back to normal when the screen turns on", i["on"]["cpu_low"] == "0")
    check("clock and governor restored", calls() == ["ARGS:", "ARGS:600", "ARGS:1200"] and open(gov).read().strip() == "ondemand")
    check("saved clock file removed", not os.path.exists(cstate))

    reset_cpu()
    run(resume + "screen off\nwait 7500\n")  # the app quits with the screen still off
    check("clock restored when the app quits", calls()[-2:] == ["ARGS:600", "ARGS:1200"] and open(gov).read().strip() == "ondemand")

    reset_cpu()
    st = state(); st["speed"] = 1.4; json.dump(st, open(f"{work}/data/state.json", "w"))
    run(resume + "screen off\nwait 7500\n")
    check("CPU left alone above 1.0x (time stretching needs it)", calls() == [])
    st = state(); st["speed"] = 1.0; json.dump(st, open(f"{work}/data/state.json", "w"))

    # the decoder sleeps while the ring is full instead of polling
    i = run(resume + "info n1\nwait 4000\ninfo n2\n")
    naps = int(i["n2"]["idle_naps"]) - int(i["n1"]["idle_naps"])
    check("decoder idles in long naps (%d in 4 s)" % naps, i["n2"]["state"] == "2" and naps <= 8)

    # automatic sync waits while the screen is off and audio is playing
    os.environ["PP_SYNC_SECONDS"] = "2"
    def count(line):
        return sum(1 for l in open(f"{work}/requests.log") if l.strip() == line)
    def syncs(script):
        open(f"{work}/requests.log", "w").close()
        run(script)
        return count("GET /subscriptions/abhi.json")
    on = syncs("wait 2500\nkey a\nwait 5000\nwait 9000\nwait 2500\n")
    off = syncs("wait 2500\nkey a\nwait 5000\nscreen off\nwait 9000\nscreen on\nwait 2500\n")
    del os.environ["PP_SYNC_SECONDS"]
    check("no automatic sync with the screen off while playing (%d vs %d)" % (off, on), on >= 6 and off <= on - 3)
    for k in ("PP_CPUCLOCK", "PP_GOVERNOR", "PP_CPULOG", "PP_CPUSTATE"): del os.environ[k]
finally:
    stop_mock(mock)
if failures:
    sys.exit(f"{failures} check(s) failed; files kept in {work}")
if os.environ.get("KEEP"): sys.exit(print("kept", work))
shutil.rmtree(work)
print("All tests passed")
