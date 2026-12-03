"""Stand-in for gpodder.net and a MinusPod feed server."""
import base64, json, os, sys, time, re
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
D = sys.argv[1]; PORT = int(sys.argv[2]); B = f"http://127.0.0.1:{PORT}"
AUTH = "Basic " + base64.b64encode(b"abhi:p@ss word").decode()
uploaded, hits = [], {}
# MOCK_NO_SETTINGS=1 imitates servers without the Settings API (e.g. oPodSync)
NO_SETTINGS = os.environ.get("MOCK_NO_SETTINGS") == "1"
CLOUD = f"{D}/cloud.json"
def cloud():
    return json.load(open(CLOUD)) if os.path.exists(CLOUD) else {"public_profile": True}
class H(BaseHTTPRequestHandler):
    def log_message(self, f, *a): sys.stderr.write("MOCK " + f % a + "\n")
    def send(self, code, body=b"", ctype="application/json", extra={}):
        if not isinstance(body, bytes): body = json.dumps(body).encode()
        self.send_response(code); self.send_header("Content-Type", ctype); self.send_header("Content-Length", str(len(body)))
        for k, v in extra.items(): self.send_header(k, v)
        self.end_headers(); self.wfile.write(body)
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if self.headers.get("Authorization") != AUTH: return self.send(401)
        j = json.loads(body)
        if self.path == "/api/2/settings/abhi/account.json":
            if NO_SETTINGS: return self.send(503, b"Not implemented", "text/plain")
            s = cloud(); s.update(j.get("set", {})); json.dump(s, open(CLOUD, "w"), indent=1)
            return self.send(200, s)
        if "/api/2/episodes/" in self.path:
            for a in j:
                assert a["action"] in ("play", "download", "delete", "new"), a
                if "total" in a: assert 0 <= a["started"] <= a["position"] <= a["total"], a
                uploaded.append(a)
            json.dump(uploaded, open(f"{D}/uploaded.json", "w"), indent=1)
        self.send(200, {"timestamp": int(time.time()), "update_urls": []})
    def do_GET(self):
        p = self.path.split("?")[0]; hits[p] = hits.get(p, 0) + 1
        open(f"{D}/requests.log", "a").write(f"GET {p}\n")
        if p.startswith(("/api/", "/subscriptions/")):
            if self.headers.get("Authorization") != AUTH: return self.send(401)
            if p == "/subscriptions/abhi.json": return self.send(200, [f"{B}/show?key=abc", f"{B}/second"])
            if p == "/api/2/episodes/abhi.json":
                return self.send(200, {"timestamp": 1790000000, "actions": [
                    {"podcast": f"{B}/show?key=abc", "episode": f"{B}/episodes/show/bbb-v9.mp3", "action": "play",
                     "timestamp": "2026-11-01T10:00:00", "started": 0, "position": 95, "total": 180},
                    {"podcast": f"{B}/second", "episode": f"{B}/episodes/s/done.mp3", "action": "play",
                     "timestamp": "2026-11-01T10:00:00Z", "position": 179, "total": 180}]})
            if p == "/api/2/settings/abhi/account.json":
                return self.send(503, b"Not implemented", "text/plain") if NO_SETTINGS else self.send(200, cloud())
            if p == "/api/2/favorites/abhi.json": return self.send(200, [])
            return self.send(404)
        assert "Authorization" not in self.headers, "credentials leaked to feed host"
        if p in ("/show", "/second"):
            items = [("bbb", "Ep 2: Ads removed &amp; “quotes” — a very long title that must be cut off neatly on screen", "03 Nov"),
                     ("aaa", "Ep 1: Still processing", "02 Nov")] if p == "/show" else [("done", "Finished one", "01 Nov")]
            x = "".join(f'<item><title><![CDATA[{t}]]></title><description><![CDATA[<p>Notes with <b>HTML</b> &amp; </item> text.</p>]]></description>'
                        f'<guid isPermaLink="false">g-{i}</guid><pubDate>Tue, {d} 2026 08:00:00 GMT</pubDate><itunes:duration>3:00</itunes:duration>'
                        f'<enclosure url="{B}/episodes/{"show" if p=="/show" else "s"}/{i}.mp3?key=abc&amp;x=1" length="1" type="audio/mpeg"/></item>' for i, t, d in items)
            return self.send(200, f'<?xml version="1.0"?><rss><channel><title>{"MinusPod Show" if p=="/show" else "Second &#8211; Show"}</title><image><title>img</title></image>{x}</channel></rss>'.encode(), "application/rss+xml")
        if p.startswith("/episodes/"):
            if "aaa" in p and hits[p] == 1: return self.send(503, b"busy", "text/plain", {"Retry-After": "4"})
            data = open(f"{D}/ep.mp3", "rb").read(); start = 0
            m = re.match(r"bytes=(\d+)-", self.headers.get("Range", ""))
            if m: start = int(m[1])
            self.send_response(206 if m else 200); self.send_header("Content-Type", "audio/mpeg")
            self.send_header("Content-Length", str(len(data) - start)); self.end_headers()
            slow = "bbb" in p
            for o in range(start, len(data), 16384):
                try: self.wfile.write(data[o:o+16384])
                except OSError: return
                if slow: time.sleep(0.08)
            return
        self.send(404)
ThreadingHTTPServer(("127.0.0.1", PORT), H).serve_forever()
