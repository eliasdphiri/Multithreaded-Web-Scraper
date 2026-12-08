# Multithreaded-Web-Scraper

[![tests](https://github.com/eliasdphiri/Multithreaded-Web-Scraper/actions/workflows/tests.yml/badge.svg)](https://github.com/eliasdphiri/Multithreaded-Web-Scraper/actions/workflows/tests.yml)

This repository contains a C++ multithread web scraper version 3 (mwsv3) designed to extract job listings from websites. It utilizes multithreading for efficient scraping and stores the extracted data in a SQLite database.

The whole program is one source file, `mwsv3.cpp`.

## Features

- Scrapes job listings from a website concurrently using a pool of worker threads that share one work queue.
- Respects robots.txt and spaces out its requests to avoid overloading the target website.
- Stays on the site it was started on, fetches every URL at most once and stops at a configurable link depth.
- Extracts job titles, locations, salaries, dates, email addresses (if available), and application links.
- Stores scraped data in a SQLite database for easy access and analysis.
- Leverages libxml2 and CURL libraries for efficient scraping and data handling.
- Validates email addresses with a built-in check; no extra library is needed.
- Date standardization logic to handle various date formats encountered on websites.
- Writes failures to an error log and shuts down cleanly on Ctrl-C or SIGTERM.

## Requirements

- Linux (the code uses POSIX signal handling and `getopt_long`; other systems are untested)
- C++17 compiler (e.g. G++)
- libxml2 development libraries
- libcurl development libraries (7.62 or newer, for its URL parsing API)
- sqlite3 development libraries
- make; pkg-config is used when present
- Python 3, only for the end-to-end test

Developed and tested with g++ 13.3, libcurl 8.5.0, libxml2 2.9.14 and SQLite 3.45.1 on Ubuntu 24.04.

## Installation

Clone this repository:

```sh
git clone https://github.com/eliasdphiri/Multithreaded-Web-Scraper.git
cd Multithreaded-Web-Scraper
```

Install the required libraries (Debian or Ubuntu):

```sh
sudo apt install g++ make pkg-config libcurl4-openssl-dev libxml2-dev libsqlite3-dev
```

Compile the code:

```sh
make
```

or, without make (replace library paths if needed):

```sh
g++ -std=c++17 -pthread -I/usr/include/libxml2 mwsv3.cpp -o web_scraper -lcurl -lxml2 -lsqlite3
```

## Usage

```sh
./web_scraper [options] START_URL
```

`START_URL` is the page the crawl starts from. It must be an absolute `http` or `https` URL.

| Option | Default | Meaning |
| --- | --- | --- |
| `-t`, `--threads N` | 8 | Number of worker threads. |
| `-d`, `--depth N` | 5 | Maximum link depth. The start URL is depth 0, pages it links to are depth 1, and so on. |
| `-o`, `--db FILE` | `job_listings.db` | SQLite database to write to. |
| `-l`, `--log FILE` | `error.log` | Error log file. |
| `-w`, `--delay-ms N` | 250 | Minimum time between two requests, in milliseconds. |
| `-T`, `--timeout N` | 10 | Timeout for one request, in seconds. |
| `-r`, `--retries N` | 3 | Attempts per URL before giving up. |
| `-m`, `--max-pages N` | 0 | Stop adding pages to the queue after N pages. 0 means no limit. |
| `-u`, `--user-agent STR` | `mwsv3/3.0 (+https://github.com/eliasdphiri/Multithreaded-Web-Scraper)` | User-Agent header sent with every request. |
| `-q`, `--quiet` | off | Do not print a line per page. |
| `-h`, `--help` | | Show the help text. |

Example:

```sh
./web_scraper --threads 4 --depth 3 --db jobs.db https://example.com/careers/
```

The scraper prints one line per page and a summary at the end:

```
[depth 0] https://example.com/careers/ (3 job listings)
[depth 1] https://example.com/careers/engineering.html (5 job listings)
Finished: 2 pages fetched, 8 job listings saved to jobs.db, 0 URLs skipped because of robots.txt, 0 errors logged to error.log
```

Exit status: 0 after a completed crawl, 1 if the crawl could not start or no page could be fetched, 2 for a command-line error, and 130 or 143 when it was stopped with Ctrl-C (SIGINT) or SIGTERM. On a signal the workers stop, the database is closed properly and everything saved up to that point is kept.

### Adapting it to a website

The scraper looks for this structure, with these class names:

```html
<div class="job-listing">
  <h2 class="job-title">Senior C++ Engineer</h2>
  <span class="job-location">Cape Town, South Africa</span>
  <span class="job-salary">ZAR 45,000 per month</span>
  <span class="date-posted">05/03/2024</span>
  <span class="due-date">2024-04-01</span>
  <a class="email-address" href="mailto:jobs@example.com">Email us</a>
  <a class="application-link" href="/apply/123">Apply now</a>
</div>
```

Real websites use their own markup. To scrape one, change the XPath expressions near `job_listing_xpath` in `mwsv3.cpp` to match its pages and compile again. Only the title is required; a listing without one is skipped.

## How the crawl works

- **Work queue.** All threads take URLs from one queue. A thread that finds the queue empty waits while any other thread is still processing a page, because that page may add links. The crawl ends when the queue is empty and no page is in progress.
- **One site only.** Only links with the same scheme, host and port as the start URL are followed. Redirects are treated like links: a redirect to another site is not followed. `mailto:`, `javascript:` and other non-HTTP links are ignored.
- **No repeats.** URLs are normalized before they are queued (relative links resolved, `..` segments and `#fragments` removed, host in lower case), and each normalized URL is fetched at most once.
- **Depth limit.** A page keeps the depth at which it was first discovered. Links on a page at the maximum depth are not followed.
- **robots.txt.** `/robots.txt` is fetched once, before any page. The scraper obeys the group for its own name (`mwsv3`, the first word of the User-Agent) if there is one, otherwise the `User-agent: *` group. `Allow` and `Disallow` rules are matched against the start of the URL path, with `*` and `$` wildcards; the longest matching rule wins. An empty `Disallow:` allows everything. If robots.txt does not exist (a 4xx answer) there are no restrictions. If it cannot be fetched at all (network error or 5xx), the crawl does not start.
- **Politeness.** All threads share one request schedule, so requests to the site start at least `--delay-ms` apart no matter how many threads there are. A `Crawl-delay` in robots.txt raises that gap but never lowers it. Extra threads help when the server answers more slowly than the delay.
- **Failures.** Network errors and HTTP 429 or 5xx answers are retried up to `--retries` times with a growing pause. Other HTTP errors are not retried. Each URL that is given up on is written to the error log with a timestamp. A response that is not HTML is skipped; one larger than 10 MB is abandoned and logged.

## Database

The scraper creates a database file named `job_listings.db` in the current directory (or the file given with `--db`). This database stores scraped job information in one table:

```sql
CREATE TABLE IF NOT EXISTS jobs (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    title TEXT NOT NULL,
    location TEXT,
    salary TEXT,
    date_posted TEXT,
    due_date TEXT,
    email_address TEXT,
    application_link TEXT,
    source_url TEXT NOT NULL,
    scraped_at TEXT NOT NULL
);
```

- `source_url` is the page the listing was found on; `scraped_at` is the UTC time it was saved (`2024-03-05T09:30:00Z`).
- A field that is missing on the page is stored as NULL.
- `date_posted` and `due_date` are converted to `YYYY-MM-DD` when the text contains a date in one of these forms: `2024-03-05`, `2024/3/5`, `05/03/2024`, `5.3.2024`, `05-03-2024`, `5 March 2024`, `5th Mar 2024`, `March 5, 2024`. Numeric dates are read day first (`05/03/2024` is 5 March); the month is taken first only when the day-first reading is impossible (`12/25/2024`). Anything else, such as "Open until filled", is stored as found.
- `email_address` is taken from a `mailto:` link or the link text, and stored only if it is a plausible address.
- `application_link` is stored as an absolute URL.
- The listings of one page are saved in one transaction.
- Running the scraper again with the same database adds new rows; it does not remove or update old ones.

Example query (needs the `sqlite3` command-line tool, `sudo apt install sqlite3`):

```sh
sqlite3 job_listings.db "SELECT title, location, due_date FROM jobs ORDER BY due_date;"
```

## Tests

```sh
make test
```

This runs two things:

- `tests/unit_tests.cpp`: checks for URL resolution, robots.txt parsing and matching, date and email handling, and field extraction.
- `tests/run_tests.py`: starts a local HTTP server on 127.0.0.1 with the small fictitious site in `tests/site`, runs the scraper against it and checks the server's request log, the database and the exit status. It covers link cycles, a link and a redirect to another host, pages disallowed by robots.txt, a chain of pages deeper than the depth limit, retries after a dropped connection and after server errors, a missing page, an oversized response, SIGINT and SIGTERM during a crawl, `Crawl-delay`, and a missing or unreachable robots.txt.

The tests never contact a machine other than the one they run on.

## Responsible use

- Scrape only websites whose terms of use allow it, and only data you are entitled to collect. Job adverts can contain personal data such as contact names and email addresses; handle it in line with the data protection rules that apply to you.
- Keep the request delay at a level the site can comfortably serve, and do not use `--user-agent` to disguise the scraper. If you run it regularly, put your own contact address in the User-Agent so the site's operator can reach you.
- robots.txt is always obeyed; there is no option to turn that off.

## Contribution

Feel free to contribute to this project by improving the scraping logic, adding support for new websites, or enhancing the extracted data.

## Author and license

Written by Elias Dan Phiri. Released under the GNU General Public License v3.0; see [LICENSE](LICENSE).
