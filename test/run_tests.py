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
finally:
    stop_mock(mock)
if failures:
    sys.exit(f"{failures} check(s) failed; files kept in {work}")
if os.environ.get("KEEP"): sys.exit(print("kept", work))
shutil.rmtree(work)
print("All tests passed")
