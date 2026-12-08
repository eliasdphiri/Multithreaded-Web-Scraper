#!/usr/bin/env python3
"""End-to-end test for the web scraper. Author: Elias Dan Phiri.

Serves the fixture site in tests/site from a local HTTP server on 127.0.0.1,
runs the scraper against it and checks the server's request log, the SQLite
output, the error log and the exit status. Nothing outside this machine is
contacted.

Usage: python3 tests/run_tests.py [path/to/web_scraper]
"""

import contextlib
import functools
import http.server
import os
import re
import shutil
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SITE = os.path.join(HERE, "site")
RUN_TIMEOUT = 120  # seconds; generous so that sanitizer builds pass too
SANITIZER_MARKERS = ("ThreadSanitizer", "AddressSanitizer", "LeakSanitizer", "runtime error:")

failures = []


def check(condition, message):
    print(("  ok    " if condition else "  FAIL  ") + message)
    if not condition:
        failures.append(message)


class RecordingHandler(http.server.SimpleHTTPRequestHandler):
    """Static file handler that records every request it answers.

    A few paths are answered from server.routes instead of from a file, for
    responses a static file cannot express: redirects, a charset header,
    server errors and a connection that drops in the middle of a page.
    """

    def do_GET(self):
        server = self.server
        with server.lock:
            server.active += 1
            server.max_active = max(server.max_active, server.active)
        try:
            if server.latency:
                time.sleep(server.latency)
            if self.path in server.routes:
                answers = server.routes[self.path]
                with server.lock:
                    hit = server.hits[self.path] = server.hits.get(self.path, 0) + 1
                status, headers, body, truncated = answers[min(hit, len(answers)) - 1]
                self.send_response(status)
                for name, value in headers.items():
                    self.send_header(name, value)
                # A truncated answer promises more bytes than it sends, then hangs up.
                self.send_header("Content-Length", str(len(body) + (1000 if truncated else 0)))
                self.end_headers()
                self.wfile.write(body)
            else:
                super().do_GET()
        finally:
            with server.lock:
                server.active -= 1

    def log_request(self, code="-", size="-"):
        with self.server.lock:
            self.server.requests.append({
                "time": time.monotonic(),
                "method": self.command,
                "path": self.path,
                "status": int(code),
                "host": self.headers.get("Host", ""),
                "agent": self.headers.get("User-Agent", ""),
            })

    def log_message(self, format, *args):
        pass


def routes(port):
    """Answers per path as (status, headers, body, truncated); the last answer repeats."""
    html = {"Content-Type": "text/html; charset=utf-8"}

    def listing(title):
        page = '<html><body><div class="job-listing"><h2 class="job-title">%s</h2></div></body></html>'
        return (page % title).encode("utf-8")

    latin2_page = ('<html><body><div class="job-listing"><h2 class="job-title">Łódź Office Lead</h2>'
                   '<span class="job-location">Łódź</span></div></body></html>')
    return {
        "/go/offsite": [(302, {"Location": "http://localhost:%d/foreign.html" % port}, b"", False)],
        "/go/secret": [(302, {"Location": "/private/secret.html"}, b"", False)],
        "/go/down": [(503, html, listing("Server Error Role"), False)],
        "/jobs/latin2": [(200, {"Content-Type": "text/html; charset=ISO-8859-2"}, latin2_page.encode("iso-8859-2"),
                          False)],
        # First a page that is cut off after a complete listing, then "too many
        # requests", then the real page. Only the last listing may reach the database.
        "/jobs/flaky": [(200, html, listing("Truncated Transfer Role"), True),
                        (429, html, listing("Rate Limited Role"), False),
                        (200, html, listing("Flaky Server Role"), False)],
        "/files/huge.html": [(200, html, b"<html><body>" + b"x" * (11 * 1024 * 1024), False)],
        "/files/empty.html": [(200, html, b"", False)],
    }


@contextlib.contextmanager
def serve(directory, latency=0.0):
    handler = functools.partial(RecordingHandler, directory=directory)
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    server.daemon_threads = True
    server.handle_error = lambda request, client_address: None  # clients that hang up are expected
    server.lock = threading.Lock()
    server.requests = []
    server.active = 0
    server.max_active = 0
    server.latency = latency
    server.routes = routes(server.server_address[1])
    server.hits = {}
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield server
    finally:
        server.shutdown()
        server.server_close()


def copy_site(destination, port):
    """Copies the fixture site, filling in the port of the local server."""
    shutil.copytree(SITE, destination)
    for root, _, files in os.walk(destination):
        for name in files:
            path = os.path.join(root, name)
            with open(path, encoding="utf-8", newline="") as handle:
                text = handle.read()
            if "__PORT__" in text:
                with open(path, "w", encoding="utf-8", newline="") as handle:
                    handle.write(text.replace("__PORT__", str(port)))


def scraper_command(scraper, workdir, name, url, *options):
    return [scraper, "--db", os.path.join(workdir, name + ".db"), "--log", os.path.join(workdir, name + ".log"),
            *options, url]


def run_scraper(scraper, workdir, name, url, *options):
    started = time.monotonic()
    result = subprocess.run(scraper_command(scraper, workdir, name, url, *options), capture_output=True, text=True,
                            timeout=RUN_TIMEOUT)
    result.elapsed = time.monotonic() - started
    check(not any(marker in result.stderr for marker in SANITIZER_MARKERS), name + ": no sanitizer reports")
    return result


def read_log(workdir, name):
    path = os.path.join(workdir, name + ".log")
    if not os.path.exists(path):
        return []
    with open(path, encoding="utf-8") as handle:
        return [line.rstrip("\n") for line in handle if line.strip()]


def read_jobs(workdir, name):
    connection = sqlite3.connect(os.path.join(workdir, name + ".db"))
    try:
        integrity = connection.execute("PRAGMA integrity_check").fetchone()[0]
        rows = connection.execute(
            "SELECT source_url, title, location, salary, date_posted, due_date, email_address, application_link, "
            "scraped_at FROM jobs ORDER BY id").fetchall()
    finally:
        connection.close()
    return integrity, rows


def test_full_crawl(scraper, workdir):
    print("Full crawl: 8 threads, depth limit 3, slow server")
    site = os.path.join(workdir, "site")
    with serve(site, latency=0.2) as server:
        port = server.server_address[1]
        copy_site(site, port)
        base = "http://127.0.0.1:%d" % port
        result = run_scraper(scraper, workdir, "full", base + "/", "--threads", "8", "--depth", "3",
                             "--delay-ms", "0")
        requests = list(server.requests)
        max_active = server.max_active

    check(result.returncode == 0, "exits on its own with status 0 (got %s)" % result.returncode)

    # Every allowed page exactly once, apart from the two that are retried; nothing else.
    expected_requests = {
        "/robots.txt": [200],
        "/": [200],
        "/jobs/engineering.html": [200],
        "/jobs/sales.html": [200],
        "/jobs/remote.html": [200],
        "/jobs/latin2": [200],
        "/jobs/flaky": [200, 429, 200],
        "/apply/eng-2.html": [200],
        "/archive": [301],
        "/archive/": [200],
        "/chain/1.html": [200],
        "/chain/2.html": [200],
        "/chain/3.html": [200],
        "/private/open.html": [200],
        "/files/brochure.txt": [200],
        "/files/huge.html": [200],
        "/files/empty.html": [200],
        "/missing.html": [404],
        "/go/offsite": [302],
        "/go/secret": [302],
        "/go/down": [503, 503, 503],
    }
    seen = {}
    for request in requests:
        seen.setdefault(request["path"], []).append(request["status"])
    print("  server log: %d requests for %d distinct paths" % (len(requests), len(seen)))
    check(seen == expected_requests,
          "server saw exactly the expected requests: %d paths, each once apart from the retries"
          % len(expected_requests))
    for path in sorted(set(seen) | set(expected_requests)):
        if seen.get(path) != expected_requests.get(path):
            print("        %s: expected %s, got %s" % (path, expected_requests.get(path), seen.get(path)))
    check(seen.get("/jobs/flaky") == [200, 429, 200] and seen.get("/go/down") == [503, 503, 503],
          "a dropped connection, HTTP 429 and HTTP 503 are retried, up to 3 attempts")

    check(requests and requests[0]["path"] == "/robots.txt", "robots.txt was the first request")
    check(not any(path.startswith("/private/") and path != "/private/open.html" for path in seen),
          "pages disallowed by robots.txt were not requested")
    check("/drafts/notes.tmp" not in seen, "the path disallowed by a wildcard rule was not requested")
    check("/foreign.html" not in seen and all(r["host"] == "127.0.0.1:%d" % port for r in requests),
          "the other host was not requested, by link or by redirect")
    check("/foreign.html (off site, not followed)" in result.stdout
          and "/private/secret.html (disallowed by robots.txt, not followed)" in result.stdout,
          "progress output marks the two redirects that were not followed")
    check("/chain/3.html" in seen and "/chain/4.html" not in seen and "/chain/5.html" not in seen,
          "the depth limit held (chain stops after depth 3)")
    check(all(r["agent"].startswith("mwsv3/") for r in requests), "every request identified the crawler")
    check(max_active >= 4, "requests overlapped: up to %d at the same time" % max_active)

    # Every job row carries its own fields.
    invalid = "https://apply.example.invalid/"
    expected_jobs = [
        ("/jobs/engineering.html", "Senior C++ Engineer", "Cape Town, South Africa", "ZAR 45,000 per month", "2024-03-05",
         "2024-04-01", "first.last+jobs@mail.example.co.uk", invalid + "eng-1"),
        ("/jobs/engineering.html", "Site Reliability Engineer", "Remote (EMEA)", "€70,000 to €85,000",
         "2024-03-12", "2024-04-12", "sre-hiring@example.com", base + "/apply/eng-2.html"),
        ("/jobs/engineering.html", "Embedded Firmware Developer", "Durban", None, "2024-06-15", "Open until filled",
         None, invalid + "eng-3?ref=board#form"),
        ("/jobs/sales.html", "Account Executive", "Pretoria", "Commission based", "2024-02-09", "2024-03-01",
         "sales.jobs@example.org", invalid + "sales-1"),
        ("/jobs/sales.html", "Sales Operations Analyst", "Stellenbosch", "ZAR 18,000", "2024-02-09", "2024-02-28",
         None, None),
        ("/jobs/remote.html", "Technical Writer", "Remote", "USD 4,000", "2024-01-20", "3 weeks from posting",
         "docs_team@sub.example.io", invalid + "writer"),
        ("/jobs/remote.html", "Data Engineer", "Remote (Africa)", "USD 6,500", "2024-01-22", "2024-02-22",
         "data-eng@example.com", invalid + "data"),
        ("/jobs/latin2", "Łódź Office Lead", "Łódź", None, None, None, None, None),
        ("/jobs/flaky", "Flaky Server Role", None, None, None, None, None, None),
        ("/archive/", "Office Manager", "Johannesburg", None, "2023-12-31", None, None, None),
        ("/chain/1.html", "Chain Job 1", "Level 1", None, None, None, None, None),
        ("/chain/2.html", "Chain Job 2", "Level 2", None, None, None, None, None),
        ("/chain/3.html", "Chain Job 3", "Level 3", None, None, None, None, None),
        ("/private/open.html", "Open Role In Private Area", "Chipata", None, None, None, None, None),
    ]
    expected_jobs = sorted((base + row[0],) + row[1:] for row in expected_jobs)
    integrity, rows = read_jobs(workdir, "full")
    check(integrity == "ok", "database passes the integrity check")
    print("  database: %d rows in jobs" % len(rows))
    actual_jobs = sorted(row[:8] for row in rows)
    check(actual_jobs == expected_jobs, "the %d job rows match the fixture pages field by field" % len(expected_jobs))
    if actual_jobs != expected_jobs:
        for row in actual_jobs:
            if row not in expected_jobs:
                print("        unexpected row: %r" % (row,))
        for row in expected_jobs:
            if row not in actual_jobs:
                print("        missing row:    %r" % (row,))
    check(all(len(row[8]) == 20 and row[8].endswith("Z") for row in rows), "every row has a UTC scraped_at")

    errors = sorted(read_log(workdir, "full"), key=lambda line: line.split(" Error: ")[-1])
    stamp = r"^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2} Error: Giving up on " + re.escape(base)
    expected_errors = [stamp + r"/files/huge\.html after 1 attempt\(s\): ",
                       stamp + r"/go/down after 3 attempt\(s\): HTTP 503$",
                       stamp + r"/missing\.html after 1 attempt\(s\): HTTP 404$"]
    check(len(errors) == 3 and all(re.search(pattern, line) for pattern, line in zip(expected_errors, errors)),
          "error log holds 3 timestamped lines: oversized page, failing page, missing page")
    if len(errors) != 3:
        for line in errors:
            print("        " + line)
    check("Finished: 12 pages fetched, 14 job listings saved" in result.stdout
          and "2 URLs skipped because of robots.txt, 3 errors" in result.stdout,
          "summary line reports 12 pages, 14 listings, 2 robots.txt skips, 3 errors")
    check("/files/empty.html skipped (empty response)" in result.stdout
          and "/files/brochure.txt skipped (text/plain)" in result.stdout,
          "the empty response and the plain text file were skipped")


def test_single_thread_and_page_limit(scraper, workdir):
    print("One thread and --max-pages 4")
    site = os.path.join(workdir, "site-limit")
    with serve(site, latency=0.05) as server:
        port = server.server_address[1]
        copy_site(site, port)
        result = run_scraper(scraper, workdir, "limit", "http://127.0.0.1:%d/" % port, "--threads", "1",
                             "--max-pages", "4", "--delay-ms", "0", "--quiet")
        requests = list(server.requests)
        max_active = server.max_active
    check(result.returncode == 0, "exits with status 0 (got %s)" % result.returncode)
    check(len(requests) == 5, "robots.txt plus exactly 4 pages were requested (got %d requests)" % len(requests))
    check(max_active == 1, "a single thread never overlaps requests")
    check(result.stdout.count("\n") == 1, "--quiet prints only the summary line")


def test_interrupt(scraper, workdir, name, signal_number, delay_ms, latency):
    """Sends a signal in the middle of a crawl and checks the shutdown.

    With a delay the signal arrives while the workers wait for their next
    request slot; with a slow server it arrives while transfers are in flight.
    """
    print("%s during a crawl (--delay-ms %d, server latency %.1f s)"
          % (signal.Signals(signal_number).name, delay_ms, latency))
    site = os.path.join(workdir, "site-" + name)
    with serve(site, latency=latency) as server:
        port = server.server_address[1]
        copy_site(site, port)
        command = scraper_command(scraper, workdir, name, "http://127.0.0.1:%d/" % port, "--delay-ms", str(delay_ms))
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        deadline = time.monotonic() + RUN_TIMEOUT
        while process.poll() is None and time.monotonic() < deadline:
            # robots.txt and the start page are done; the crawl is under way.
            if len(server.requests) >= 3 or (latency and len(server.requests) >= 2 and server.active >= 2):
                break
            time.sleep(0.02)
        in_flight = server.active
        process.send_signal(signal_number)
        signalled = time.monotonic()
        try:
            stdout, stderr = process.communicate(timeout=RUN_TIMEOUT)
        except subprocess.TimeoutExpired:
            process.kill()
            stdout, stderr = process.communicate()
        stopped_after = time.monotonic() - signalled
        requests = list(server.requests)

    check(process.returncode == 128 + signal_number,
          "exit status is %d (got %s)" % (128 + signal_number, process.returncode))
    check(stopped_after < 5, "stopped %.2f s after the signal" % stopped_after)
    check(2 <= len(requests) < 27, "crawl was cut short (%d of 27 requests answered)" % len(requests))
    check("Interrupted:" in stdout, "summary line says the crawl was interrupted")
    check(not any(marker in stderr for marker in SANITIZER_MARKERS), "no sanitizer reports")
    if latency:
        check(in_flight >= 2, "%d transfers were in flight when the signal was sent" % in_flight)
    else:
        gaps = [b["time"] - a["time"] for a, b in zip(requests, requests[1:])]
        check(all(gap >= delay_ms / 1000.0 - 0.05 for gap in gaps),
              "requests were at least %d ms apart (smallest gap %.2f s)" % (delay_ms, min(gaps) if gaps else 0))
    integrity, rows = read_jobs(workdir, name)
    fetched = {"http://127.0.0.1:%d%s" % (port, r["path"]) for r in requests}
    check(integrity == "ok" and all(row[0] in fetched for row in rows),
          "database is intact and holds only rows from pages that were fetched (%d rows)" % len(rows))


def write_small_site(directory, robots):
    os.makedirs(directory)
    pages = {"index.html": '<a href="a.html">a</a> <a href="b.html">b</a>', "a.html": "<p>a</p>", "b.html": "<p>b</p>"}
    for name, body in pages.items():
        with open(os.path.join(directory, name), "w", encoding="utf-8") as handle:
            handle.write("<!DOCTYPE html><html><body>%s</body></html>\n" % body)
    if robots is not None:
        with open(os.path.join(directory, "robots.txt"), "w", encoding="utf-8") as handle:
            handle.write(robots)


def test_crawl_delay(scraper, workdir):
    print("Crawl-delay from robots.txt")
    site = os.path.join(workdir, "site-delay")
    write_small_site(site, "User-agent: *\nCrawl-delay: 0.5\n")
    with serve(site) as server:
        result = run_scraper(scraper, workdir, "delay", "http://127.0.0.1:%d/" % server.server_address[1],
                             "--delay-ms", "0")
        requests = list(server.requests)
    check(result.returncode == 0 and len(requests) == 4, "robots.txt and 3 pages fetched")
    gaps = [b["time"] - a["time"] for a, b in zip(requests[1:], requests[2:])]
    check(len(gaps) == 2 and all(gap >= 0.45 for gap in gaps),
          "page requests were at least 0.5 s apart despite --delay-ms 0 (smallest gap %.2f s)"
          % (min(gaps) if gaps else 0))


def test_robots_edge_cases(scraper, workdir):
    print("robots.txt missing, blocking everything, unreachable")
    site = os.path.join(workdir, "site-norobots")
    write_small_site(site, None)
    with serve(site) as server:
        result = run_scraper(scraper, workdir, "norobots", "http://127.0.0.1:%d/" % server.server_address[1],
                             "--delay-ms", "0")
        paths = sorted(r["path"] for r in server.requests)
    check(result.returncode == 0 and paths == ["/", "/a.html", "/b.html", "/robots.txt"],
          "a 404 for robots.txt means no restrictions: all 3 pages fetched")

    site = os.path.join(workdir, "site-blocked")
    write_small_site(site, "User-agent: *\nDisallow: /\n")
    with serve(site) as server:
        result = run_scraper(scraper, workdir, "blocked", "http://127.0.0.1:%d/" % server.server_address[1],
                             "--delay-ms", "0")
        paths = [r["path"] for r in server.requests]
    check(result.returncode == 1 and paths == ["/robots.txt"], "Disallow: / stops the crawl before the first page")

    with serve(site) as server:
        server.routes["/robots.txt"] = [(503, {"Content-Type": "text/plain"}, b"try again later\n", False)]
        result = run_scraper(scraper, workdir, "robots503", "http://127.0.0.1:%d/" % server.server_address[1],
                             "--delay-ms", "0", "--retries", "2")
        paths = [r["path"] for r in server.requests]
    errors = read_log(workdir, "robots503")
    check(result.returncode == 1 and paths == ["/robots.txt", "/robots.txt"] and len(errors) == 1
          and "HTTP 503" in errors[0],
          "no crawl when robots.txt answers 503 (2 attempts, status 1, one error logged)")

    with serve(site) as server:
        closed_port = server.server_address[1]
    result = run_scraper(scraper, workdir, "unreachable", "http://127.0.0.1:%d/" % closed_port, "--delay-ms", "0",
                         "--retries", "1")
    errors = read_log(workdir, "unreachable")
    check(result.returncode == 1 and len(errors) == 1 and "robots.txt" in errors[0],
          "no crawl when the server cannot be reached (status 1, one error logged)")


def test_exit_statuses(scraper, workdir):
    print("Exit status for bad arguments and for a start page that cannot be fetched")
    unused = ["--db", os.path.join(workdir, "unused.db"), "--log", os.path.join(workdir, "unused.log")]
    for arguments in ([], ["--threads", "0", "http://127.0.0.1:1/"], ["--no-such-option", "http://127.0.0.1:1/"],
                      ["ftp://127.0.0.1/"], ["not a url"]):
        result = subprocess.run([scraper] + unused + arguments, capture_output=True, text=True, timeout=RUN_TIMEOUT)
        check(result.returncode == 2, "status 2 for arguments %r" % (arguments,))
    check(not os.path.exists(unused[1]), "no database is created for bad arguments")

    site = os.path.join(workdir, "site-nostart")
    write_small_site(site, None)
    with serve(site) as server:
        result = run_scraper(scraper, workdir, "nostart", "http://127.0.0.1:%d/nope.html" % server.server_address[1],
                             "--delay-ms", "0")
    check(result.returncode == 1 and "Finished: 0 pages fetched" in result.stdout,
          "status 1 when the start page answers 404")


def main():
    scraper = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, os.pardir, "web_scraper"))
    if not os.access(scraper, os.X_OK):
        sys.exit("scraper binary not found: %s (run 'make' first)" % scraper)

    workdir = tempfile.mkdtemp(prefix="mws-test-")
    try:
        test_full_crawl(scraper, workdir)
        test_single_thread_and_page_limit(scraper, workdir)
        test_interrupt(scraper, workdir, "sigint", signal.SIGINT, delay_ms=400, latency=0.0)
        test_interrupt(scraper, workdir, "sigterm", signal.SIGTERM, delay_ms=0, latency=2.0)
        test_crawl_delay(scraper, workdir)
        test_robots_edge_cases(scraper, workdir)
        test_exit_statuses(scraper, workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print("\n%d check(s) failed" % len(failures))
        sys.exit(1)
    print("\nAll checks passed")


if __name__ == "__main__":
    main()
