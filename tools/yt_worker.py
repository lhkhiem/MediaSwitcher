#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Persistent warm yt-dlp resolver & range-chunk proxy worker for MediaSwitcher.
Communicates with ObsYouTubeService over UTF-8 line-delimited JSON (stdin -> stdout)
and proxies YouTube googlevideo streams over 127.0.0.1 using yt-dlp's own networking
session + &range=start-end chunking so FFmpeg never hits HTTP 403 / SABR throttling.
"""

import collections
import http.server
import json
import os
import socketserver
import sys
import threading
import time
import urllib.parse
import uuid

if hasattr(sys.stdin, "reconfigure"):
    sys.stdin.reconfigure(encoding="utf-8", errors="replace")
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
if hasattr(sys.stderr, "reconfigure"):
    sys.stderr.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)

import yt_dlp  # noqa: E402

_stdout_lock = threading.Lock()


def send_json(payload: dict) -> None:
    line = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
    with _stdout_lock:
        sys.stdout.write(line + "\n")
        sys.stdout.flush()


class SilentLogger:
    def debug(self, msg):
        pass

    def info(self, msg):
        pass

    def warning(self, msg):
        pass

    def error(self, msg):
        pass


def normalize_youtube_url(raw_url: str) -> str:
    parsed = urllib.parse.urlsplit(raw_url.strip())
    host = (parsed.hostname or "").lower()
    path = parsed.path or ""
    if host == "youtu.be":
        vid = path.strip("/").split("/")[0]
        if vid:
            return f"https://www.youtube.com/watch?v={vid}"
    query = urllib.parse.parse_qs(parsed.query)
    if "v" in query and query["v"]:
        vid = query["v"][0].strip()
        if vid:
            return f"https://www.youtube.com/watch?v={vid}"
    for prefix in ("/live/", "/shorts/", "/embed/"):
        if path.startswith(prefix):
            vid = path[len(prefix):].split("/")[0].strip()
            if vid:
                if prefix == "/live/":
                    return f"https://www.youtube.com/live/{vid}"
                return f"https://www.youtube.com/watch?v={vid}"
    return raw_url.strip()


def clean_headers(headers: dict | None) -> dict[str, str]:
    if not headers:
        return {}
    out: dict[str, str] = {}
    for k, v in headers.items():
        if k and v is not None:
            out[str(k)] = str(v)
    return out


def is_usable_stream_fmt(fmt: dict) -> bool:
    url = fmt.get("url")
    if not url or not isinstance(url, str):
        return False
    proto = (fmt.get("protocol") or "").lower()
    if "sabr" in proto or "drm" in proto or fmt.get("has_drm"):
        return False
    if proto in ("mhtml", "http_dash_segments"):
        return False
    return url.startswith("http://") or url.startswith("https://")


class LocalRangeProxy:
    """
    Proxies YouTube HTTPS media streams over 127.0.0.1 using yt-dlp's own
    authenticated session and &range=start-end chunking (first burst 512 KB for
    instant first keyframe, then 8 MB high-throughput chunks).
    """

    def __init__(self, urlopen_fn):
        self._urlopen = urlopen_fn
        self._lock = threading.Lock()
        self._tracks: collections.OrderedDict[str, dict] = collections.OrderedDict()
        self._server = self._start_server()
        self.port = self._server.server_address[1]

    def _start_server(self):
        proxy_self = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_GET(self):
                parts = self.path.split("?", 1)[0].strip("/").split("/")
                if len(parts) != 2 or parts[0] != "track":
                    self.send_error(404)
                    return
                track = proxy_self.get_track(parts[1])
                if not track:
                    self.send_error(404)
                    return

                base_url = track["url"]
                headers = dict(track["headers"])
                headers.pop("Range", None)
                headers.pop("range", None)
                chunk_size = int(track.get("chunk_size") or (8 * 1024 * 1024))
                filesize = track.get("filesize")
                urlopen_fn = track["urlopen"]

                pos = 0
                first_burst = True
                headers_sent = False
                try:
                    while True:
                        if filesize and pos >= filesize:
                            break
                        sz = 524288 if first_burst else chunk_size
                        first_burst = False
                        end = pos + sz - 1
                        if filesize and end >= filesize:
                            end = filesize - 1
                        sep = "&" if "?" in base_url else "?"
                        chunk_url = f"{base_url}{sep}range={pos}-{end}"

                        got = 0
                        retries = 0
                        while retries < 3:
                            try:
                                req = yt_dlp.networking.Request(chunk_url, headers=headers)
                                resp = urlopen_fn(req)
                                try:
                                    if not headers_sent:
                                        self.send_response(200)
                                        self.send_header("Content-Type", "application/octet-stream")
                                        self.end_headers()
                                        headers_sent = True
                                    while True:
                                        data = resp.read(65536)
                                        if not data:
                                            break
                                        self.wfile.write(data)
                                        got += len(data)
                                    self.wfile.flush()
                                finally:
                                    resp.close()
                                break
                            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                                return
                            except Exception as exc:
                                retries += 1
                                if got > 0 or retries >= 3:
                                    sys.stderr.write(f"Proxy upstream error: {exc}\n")
                                    if not headers_sent:
                                        self.send_error(502)
                                    return
                                time.sleep(0.15 * retries)

                        if got < sz:
                            break
                        pos += got
                except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, OSError):
                    pass
                except Exception as exc:
                    sys.stderr.write(f"Proxy stream error: {exc}\n")

        class ThreadedServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
            daemon_threads = True
            allow_reuse_address = True

        srv = ThreadedServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        return srv

    def register_fmt(self, fmt: dict, base_headers: dict[str, str], urlopen_fn) -> str:
        proto = (fmt.get("protocol") or "").lower()
        raw_url = fmt.get("url") or ""
        if not raw_url or "m3u8" in proto:
            return raw_url

        token = uuid.uuid4().hex
        headers = dict(base_headers)
        headers.update(clean_headers(fmt.get("http_headers")))
        dl_opts = fmt.get("downloader_options") or {}
        chunk_size = int(dl_opts.get("http_chunk_size") or (8 * 1024 * 1024))
        filesize = fmt.get("filesize") or fmt.get("filesize_approx")

        with self._lock:
            self._tracks[token] = {
                "url": raw_url,
                "headers": headers,
                "chunk_size": chunk_size,
                "filesize": int(filesize) if isinstance(filesize, (int, float)) and filesize > 0 else None,
                "urlopen": urlopen_fn,
            }
            while len(self._tracks) > 64:
                self._tracks.popitem(last=False)

        return f"http://127.0.0.1:{self.port}/track/{token}"

    def get_track(self, token: str) -> dict | None:
        with self._lock:
            return self._tracks.get(token)


class WarmResolver:
    def __init__(self, cache_dir: str, ffmpeg_dir: str, js_runtime_spec: str):
        self._extract_lock = threading.Lock()
        base_opts: dict = {
            "quiet": True,
            "no_warnings": True,
            "noplaylist": True,
            "skip_download": True,
            "extract_flat": False,
            "socket_timeout": 8,
            "logger": SilentLogger(),
        }
        if cache_dir:
            os.makedirs(cache_dir, exist_ok=True)
            base_opts["cache_dir"] = cache_dir
        if ffmpeg_dir:
            base_opts["ffmpeg_location"] = ffmpeg_dir
        if js_runtime_spec and ":" in js_runtime_spec:
            rt_name, rt_path = js_runtime_spec.split(":", 1)
            if rt_name and rt_path and os.path.exists(rt_path):
                base_opts["js_runtimes"] = {rt_name: {"path": rt_path}}

        # Primary ultra-fast JS-less Apple visionOS client (~1.0s resolve, zero 403 on https 137/140 & HLS 270/234!)
        fast_opts = dict(base_opts)
        fast_opts["extractor_args"] = {"youtube": {"player_client": ["visionos"]}}
        self._fast_ydl = yt_dlp.YoutubeDL(fast_opts)
        # Full multi-client + Deno EJS fallback for live streams or edge cases
        self._full_ydl = yt_dlp.YoutubeDL(dict(base_opts))
        self._proxy = LocalRangeProxy(self._fast_ydl.urlopen)

    def warmup_connection(self) -> None:
        try:
            req = yt_dlp.networking.Request("https://www.youtube.com/generate_204", method="HEAD")
            self._fast_ydl.urlopen(req).close()
        except Exception:
            pass

    def _pick_best_streams(self, info: dict, max_height: int, urlopen_fn) -> dict:
        is_live = bool(info.get("is_live"))
        formats = [f for f in (info.get("formats") or []) if isinstance(f, dict) and is_usable_stream_fmt(f)]
        base_headers = clean_headers(info.get("http_headers"))

        if is_live:
            live_candidates = [
                f for f in formats
                if (f.get("vcodec") not in (None, "none"))
                and ((f.get("height") or 0) <= max_height or not f.get("height"))
            ]
            if not live_candidates:
                live_candidates = [f for f in formats if f.get("vcodec") not in (None, "none")]
            if not live_candidates and info.get("url"):
                return {"live_url": info["url"], "live_headers": base_headers}

            live_candidates.sort(
                key=lambda f: (
                    1 if "m3u8" in (f.get("protocol") or "") else 0,
                    1 if f.get("acodec") not in (None, "none") else 0,
                    f.get("height") or 0,
                    f.get("tbr") or 0.0,
                ),
                reverse=True,
            )
            chosen = live_candidates[0] if live_candidates else {}
            return {
                "live_url": chosen.get("url") or info.get("manifest_url") or info.get("url") or "",
                "live_headers": clean_headers(chosen.get("http_headers")) or base_headers,
            }

        video_only = [
            f for f in formats
            if f.get("vcodec") not in (None, "none")
            and f.get("acodec") in (None, "none")
            and ((f.get("height") or 0) <= max_height or max_height <= 0)
        ]
        if not video_only:
            video_only = [
                f for f in formats
                if f.get("vcodec") not in (None, "none") and f.get("acodec") in (None, "none")
            ]

        def video_rank(f: dict):
            proto = (f.get("protocol") or "").lower()
            vcodec = (f.get("vcodec") or "").lower()
            height = f.get("height") or 0
            fps = f.get("fps") or 0
            tbr = f.get("tbr") or 0.0
            is_https = 1 if proto in ("https", "http") else 0
            is_h264 = 2 if vcodec.startswith("avc1") else (1 if vcodec.startswith("vp9") else 0)
            return (is_https, height <= max_height, height, is_h264, fps <= 60, tbr)

        video_only.sort(key=video_rank, reverse=True)

        audio_only = [
            f for f in formats
            if f.get("vcodec") in (None, "none")
            and (
                f.get("acodec") not in (None, "none")
                or f.get("audio_ext") not in (None, "none")
            )
            and (f.get("protocol") or "").lower() != "mhtml"
        ]

        def audio_rank(f: dict):
            proto = (f.get("protocol") or "").lower()
            acodec = (f.get("acodec") or "").lower()
            abr = f.get("abr") or f.get("tbr") or 0.0
            is_https = 1 if proto in ("https", "http") else 0
            is_aac = 1 if acodec.startswith("mp4a") else 0
            lang_pref = f.get("language_preference") or 0
            src_pref = f.get("source_preference") or 0
            return (is_https, lang_pref, is_aac, src_pref, abr)

        audio_only.sort(key=audio_rank, reverse=True)

        muxed = [
            f for f in formats
            if f.get("vcodec") not in (None, "none")
            and f.get("acodec") not in (None, "none")
            and ((f.get("height") or 0) <= max_height or max_height <= 0)
        ]
        muxed.sort(
            key=lambda f: (
                f.get("height") or 0,
                1 if (f.get("vcodec") or "").lower().startswith("avc1") else 0,
                f.get("tbr") or 0.0,
            ),
            reverse=True,
        )

        best_v = video_only[0] if video_only else None
        best_a = audio_only[0] if audio_only else None
        best_m = muxed[0] if muxed else None

        return {
            "video_url": self._proxy.register_fmt(best_v, base_headers, urlopen_fn) if best_v else "",
            "video_headers": {},
            "video_codec": (best_v.get("vcodec") or "") if best_v else "",
            "video_height": int(best_v.get("height") or 0) if best_v else 0,
            "video_protocol": (best_v.get("protocol") or "") if best_v else "",
            "audio_url": self._proxy.register_fmt(best_a, base_headers, urlopen_fn) if best_a else "",
            "audio_headers": {},
            "audio_codec": (best_a.get("acodec") or "") if best_a else "",
            "audio_protocol": (best_a.get("protocol") or "") if best_a else "",
            "muxed_url": self._proxy.register_fmt(best_m, base_headers, urlopen_fn) if best_m else "",
            "muxed_headers": {},
            "muxed_height": int(best_m.get("height") or 0) if best_m else 0,
        }

    def resolve(self, raw_url: str, max_height: int) -> dict:
        t0 = time.perf_counter()
        url = normalize_youtube_url(raw_url)
        use_full = "/live/" in url
        info = None
        used_ydl = self._fast_ydl
        with self._extract_lock:
            if not use_full:
                try:
                    info = self._fast_ydl.extract_info(url, download=False, process=True)
                    if isinstance(info, dict) and info.get("is_live"):
                        has_m3u8 = any("m3u8" in (f.get("protocol") or "") for f in (info.get("formats") or []))
                        if not has_m3u8 and not info.get("manifest_url"):
                            info = self._full_ydl.extract_info(url, download=False, process=True)
                            used_ydl = self._full_ydl
                except Exception:
                    info = self._full_ydl.extract_info(url, download=False, process=True)
                    used_ydl = self._full_ydl
            else:
                info = self._full_ydl.extract_info(url, download=False, process=True)
                used_ydl = self._full_ydl

        if not isinstance(info, dict):
            raise RuntimeError("Không đọc được metadata từ YouTube.")
        if info.get("_type") == "playlist" and info.get("entries"):
            for entry in info["entries"]:
                if isinstance(entry, dict):
                    info = entry
                    break

        duration_sec = float(info.get("duration") or 0.0)
        streams = self._pick_best_streams(info, max_height if max_height > 0 else 1080, used_ydl.urlopen)
        elapsed_ms = int((time.perf_counter() - t0) * 1000)

        out = {
            "id": str(info.get("id") or ""),
            "title": str(info.get("title") or "").strip(),
            "duration_ms": int(max(0.0, duration_sec) * 1000.0),
            "is_live": bool(info.get("is_live")),
            "thumbnail": str(info.get("thumbnail") or ""),
            "elapsed_ms": elapsed_ms,
        }
        out.update(streams)
        return out


def main() -> None:
    cache_dir = os.environ.get("MS_YTDLP_CACHE_DIR", "")
    ffmpeg_dir = os.environ.get("MS_FFMPEG_DIR", "")
    js_runtime = os.environ.get("MS_JS_RUNTIME", "")

    resolver = WarmResolver(cache_dir=cache_dir, ffmpeg_dir=ffmpeg_dir, js_runtime_spec=js_runtime)
    send_json({"type": "ready", "version": yt_dlp.version.__version__, "proxy_port": resolver._proxy.port})

    threading.Thread(target=resolver.warmup_connection, daemon=True).start()

    def handle_request(msg: dict) -> None:
        req_id = msg.get("req_id", 0)
        url = str(msg.get("url") or "")
        max_height = int(msg.get("max_height") or 1080)
        try:
            data = resolver.resolve(url, max_height)
            data["type"] = "result"
            data["req_id"] = req_id
            data["ok"] = True
            send_json(data)
        except Exception as exc:
            send_json({
                "type": "result",
                "req_id": req_id,
                "ok": False,
                "error": str(exc),
            })

    for raw_line in sys.stdin:
        line = raw_line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except Exception:
            continue
        cmd = msg.get("cmd")
        if cmd == "quit":
            break
        if cmd == "ping":
            send_json({"type": "pong", "req_id": msg.get("req_id", 0)})
            continue
        if cmd == "resolve":
            threading.Thread(target=handle_request, args=(msg,), daemon=True).start()

    os._exit(0)


if __name__ == "__main__":
    main()
