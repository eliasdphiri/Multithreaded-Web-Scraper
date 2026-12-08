// mwsv3.cpp
// Multithreaded web scraper for job listings, version 3.
// Author: Elias Dan Phiri
//
// Crawls one website starting from a single URL, extracts job listings with
// libxml2 XPath queries and stores them in a SQLite database. A fixed pool of
// worker threads shares one work queue. The crawl stays on the origin of the
// start URL, obeys robots.txt, never fetches a URL twice and stops at a
// configurable link depth.
//
// Build with "make", or directly with:
//   g++ -std=c++17 -pthread -I/usr/include/libxml2 mwsv3.cpp -o web_scraper -lcurl -lxml2 -lsqlite3

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <getopt.h>

#include <curl/curl.h>
#include <libxml/HTMLparser.h>
#include <libxml/xpath.h>
#include <sqlite3.h>

// ---------------------------------------------------------------------------
// Configuration (set once from the command line, read-only afterwards)
// ---------------------------------------------------------------------------

struct Config {
    std::string start_url;                       // required positional argument
    int max_threads = 8;                         // worker threads
    int max_depth = 5;                           // link depth; the start URL is depth 0
    std::string db_path = "job_listings.db";     // SQLite output file
    std::string log_path = "error.log";          // error log file
    std::string user_agent =
        "mwsv3/3.0 (+https://github.com/eliasdphiri/Multithreaded-Web-Scraper)";
    int delay_ms = 250;                          // minimum gap between two requests
    int timeout_s = 10;                          // per-request timeout
    int max_retries = 3;                         // attempts per URL
    long max_pages = 0;                          // 0 means no limit
    bool quiet = false;                          // suppress the per-page progress lines
};

struct JobInfo {
    std::string title;
    std::string location;
    std::string salary;
    std::string datePosted;
    std::string dueDate;
    std::string emailAddress;
    std::string applicationLink;
};

struct RobotsRule {
    bool allow;
    std::string pattern;
};

struct RobotsRules {
    std::vector<RobotsRule> rules;
    long crawl_delay_ms = 0;
};

// Responses larger than this are abandoned.
const size_t max_body_bytes = 10 * 1024 * 1024;

// ---------------------------------------------------------------------------
// Global state
// ---------------------------------------------------------------------------

Config config;
std::string start_origin;                        // scheme://host[:port] of the start URL

// Locks: url_mutex guards the work queue state below (url_queue, visited_urls,
// in_flight, pages_queued); file_mutex the error log; db_mutex the database
// handle and statement; rate_mutex the request schedule; output_mutex
// standard output.
std::mutex url_mutex, file_mutex, db_mutex, rate_mutex, output_mutex;
std::condition_variable url_cv;
std::queue<std::pair<std::string, int>> url_queue;
std::unordered_set<std::string> visited_urls;
int in_flight = 0;                               // URLs taken from the queue and still being processed
long pages_queued = 0;

// Database and log, opened once in initialize_db_and_log().
sqlite3* db = nullptr;
sqlite3_stmt* insert_stmt = nullptr;
std::ofstream error_log;

// robots.txt rules, parsed once in main() before the workers start.
RobotsRules robots_rules;

// Politeness: start times of consecutive requests are at least request_delay apart.
std::chrono::milliseconds request_delay{0};
std::chrono::steady_clock::time_point next_request_time;

// Shutdown flag. It is the only state the signal handler touches.
static_assert(std::atomic<bool>::is_always_lock_free, "the stop flag must be lock-free");
std::atomic<bool> stop_requested{false};
volatile std::sig_atomic_t stop_signal = 0;

// Counters for the final summary.
std::atomic<long> pages_fetched{0}, jobs_saved{0}, robots_skipped{0}, errors_logged{0};

// ---------------------------------------------------------------------------
// RAII wrappers for the C libraries, so every exit path frees its resources
// ---------------------------------------------------------------------------

struct CurlEasyDeleter { void operator()(CURL* handle) const { curl_easy_cleanup(handle); } };
struct CurlUrlDeleter { void operator()(CURLU* handle) const { curl_url_cleanup(handle); } };
struct XmlDocDeleter { void operator()(xmlDoc* doc) const { xmlFreeDoc(doc); } };
struct XPathContextDeleter { void operator()(xmlXPathContext* ctx) const { xmlXPathFreeContext(ctx); } };
struct XPathObjectDeleter { void operator()(xmlXPathObject* obj) const { xmlXPathFreeObject(obj); } };

using CurlEasyPtr = std::unique_ptr<CURL, CurlEasyDeleter>;
using CurlUrlPtr = std::unique_ptr<CURLU, CurlUrlDeleter>;
using XmlDocPtr = std::unique_ptr<xmlDoc, XmlDocDeleter>;
using XPathContextPtr = std::unique_ptr<xmlXPathContext, XPathContextDeleter>;
using XPathObjectPtr = std::unique_ptr<xmlXPathObject, XPathObjectDeleter>;

// ---------------------------------------------------------------------------
// Function prototypes
// ---------------------------------------------------------------------------

std::string normalize_url(const std::string& url);
std::string make_absolute_url(const std::string& base_url, const std::string& relative_url);
static size_t WriteCallback(char* contents, size_t size, size_t nmemb, void* userdata);
std::vector<JobInfo> parse_html(htmlDocPtr doc, const std::string& page_url);
std::vector<std::string> extract_links(htmlDocPtr doc, const std::string& page_url);
RobotsRules parse_robots_txt(const std::string& content, const std::string& product_token);
bool fetch_robots_txt();
bool is_allowed(const std::string& url);
bool enqueue_url(const std::string& url, int depth);
void save_to_db(const std::string& url, const std::vector<JobInfo>& jobs);
void scrape_url(CURL* curl, const std::string& url, int depth, int max_retries);
void worker(int id);
void signal_handler(int signal_num);
void log_error(const std::string& message);
std::string standardize_date(const std::string& date);
bool validate_email(const std::string& email);
bool initialize_db_and_log();
void cleanup_db_and_log();

// ---------------------------------------------------------------------------
// Small string and time helpers
// ---------------------------------------------------------------------------

static bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static bool is_ascii_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool is_ascii_digit(char c) { return c >= '0' && c <= '9'; }

static std::string to_lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

static std::string trim(const std::string& text) {
    size_t begin = 0, end = text.size();
    while (begin < end && is_space(text[begin])) ++begin;
    while (end > begin && is_space(text[end - 1])) --end;
    return text.substr(begin, end - begin);
}

// Trims the text and collapses every run of whitespace (including UTF-8
// non-breaking spaces) into a single space.
static std::string clean_text(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    bool pending_space = false;
    for (size_t i = 0; i < text.size(); ++i) {
        bool space = is_space(text[i]);
        if (!space && text[i] == '\xC2' && i + 1 < text.size() && text[i + 1] == '\xA0') {
            space = true;
            ++i;
        }
        if (space) {
            pending_space = !out.empty();
        } else {
            if (pending_space) out += ' ';
            pending_space = false;
            out += text[i];
        }
    }
    return out;
}

// std::localtime and std::gmtime share a static buffer, so the reentrant
// variants are used instead.
static std::string format_time(const char* format, bool utc) {
    const std::time_t now = std::time(nullptr);
    std::tm parts{};
    if (utc) {
        gmtime_r(&now, &parts);
    } else {
        localtime_r(&now, &parts);
    }
    char buffer[40];
    const size_t written = std::strftime(buffer, sizeof(buffer), format, &parts);
    return std::string(buffer, written);
}

static bool sleep_until_or_stop(std::chrono::steady_clock::time_point deadline) {
    while (!stop_requested.load()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return true;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::min(remaining + std::chrono::milliseconds(1),
                                             std::chrono::milliseconds(50)));
    }
    return false;
}

static void report(const std::string& line) {
    if (config.quiet) return;
    std::lock_guard<std::mutex> lock(output_mutex);
    std::cout << line << std::endl;
}

void log_error(const std::string& message) {
    ++errors_logged;
    const std::string line = format_time("%Y-%m-%d %H:%M:%S", false) + " Error: " + message;
    std::lock_guard<std::mutex> lock(file_mutex);
    if (error_log.is_open()) {
        error_log << line << std::endl;
    } else {
        std::cerr << line << std::endl;
    }
}

// ---------------------------------------------------------------------------
// URL handling (libcurl URL API, RFC 3986 resolution)
// ---------------------------------------------------------------------------

static std::string url_part(CURLU* handle, CURLUPart part, unsigned int flags = 0) {
    char* value = nullptr;
    std::string out;
    if (curl_url_get(handle, part, &value, flags) == CURLUE_OK && value) out = value;
    curl_free(value);
    return out;
}

static bool is_http_scheme(const std::string& scheme) {
    return scheme == "http" || scheme == "https";
}

// Resolves a link found on a page against the URL of that page. Handles
// absolute links, "/rooted" and "relative/../paths", "?query" and "#fragment"
// references. Returns an empty string for empty or malformed links and for
// anything that is not http or https (mailto:, javascript:, tel: and so on).
std::string make_absolute_url(const std::string& base_url, const std::string& relative_url) {
    const std::string reference = trim(relative_url);
    if (reference.empty()) return "";

    CurlUrlPtr handle(curl_url());
    if (!handle) return "";
    if (!base_url.empty() &&
        curl_url_set(handle.get(), CURLUPART_URL, base_url.c_str(), 0) != CURLUE_OK) {
        return "";
    }
    if (reference[0] == '#') {
        // Same-document reference: only the fragment changes. Done by hand
        // because some libcurl versions resolve "#x" against the directory of
        // the base URL and lose its file name and query.
        if (base_url.empty()) return "";
        const char* fragment = reference.size() > 1 ? reference.c_str() + 1 : nullptr;
        if (curl_url_set(handle.get(), CURLUPART_FRAGMENT, fragment, CURLU_URLENCODE) != CURLUE_OK) return "";
    } else if (curl_url_set(handle.get(), CURLUPART_URL, reference.c_str(), CURLU_URLENCODE) != CURLUE_OK) {
        return "";
    }
    if (!is_http_scheme(url_part(handle.get(), CURLUPART_SCHEME))) return "";
    return url_part(handle.get(), CURLUPART_URL);
}

// Canonical form of an absolute URL, used as the key for the visited set:
// lower-case scheme and host, no default port, dot segments removed, "/" as
// the path when there is none, and no fragment. Returns an empty string if
// the URL is malformed or not http or https.
std::string normalize_url(const std::string& url) {
    CurlUrlPtr handle(curl_url());
    if (!handle ||
        curl_url_set(handle.get(), CURLUPART_URL, trim(url).c_str(), CURLU_URLENCODE) != CURLUE_OK) {
        return "";
    }
    if (!is_http_scheme(url_part(handle.get(), CURLUPART_SCHEME))) return "";

    const std::string host = to_lower(url_part(handle.get(), CURLUPART_HOST));
    if (host.empty() || curl_url_set(handle.get(), CURLUPART_HOST, host.c_str(), 0) != CURLUE_OK) {
        return "";
    }
    curl_url_set(handle.get(), CURLUPART_FRAGMENT, nullptr, 0);
    return url_part(handle.get(), CURLUPART_URL, CURLU_NO_DEFAULT_PORT);
}

// "scheme://host[:port]" of a URL. robots.txt applies per origin, so this is
// also the boundary of the crawl.
static std::string url_origin(const std::string& url) {
    CurlUrlPtr handle(curl_url());
    if (!handle || curl_url_set(handle.get(), CURLUPART_URL, url.c_str(), 0) != CURLUE_OK) return "";
    std::string origin = url_part(handle.get(), CURLUPART_SCHEME) + "://" +
                         to_lower(url_part(handle.get(), CURLUPART_HOST));
    const std::string port = url_part(handle.get(), CURLUPART_PORT, CURLU_NO_DEFAULT_PORT);
    if (!port.empty()) origin += ":" + port;
    return origin;
}

// Path plus query string: the part of a URL that robots.txt rules match.
static std::string url_path_and_query(const std::string& url) {
    CurlUrlPtr handle(curl_url());
    if (!handle || curl_url_set(handle.get(), CURLUPART_URL, url.c_str(), 0) != CURLUE_OK) return "/";
    std::string path = url_part(handle.get(), CURLUPART_PATH);
    if (path.empty()) path = "/";
    const std::string query = url_part(handle.get(), CURLUPART_QUERY);
    if (!query.empty()) path += "?" + query;
    return path;
}

// ---------------------------------------------------------------------------
// Field clean-up: dates and email addresses
// ---------------------------------------------------------------------------

static int month_from_name(const std::string& name) {
    static const char* const months[] = {"january", "february", "march", "april", "may", "june", "july",
                                         "august", "september", "october", "november", "december"};
    const std::string lower = to_lower(name);
    if (lower.size() < 3) return 0;
    for (int i = 0; i < 12; ++i) {
        const std::string full = months[i];
        if (lower == full || lower == full.substr(0, 3) || (i == 8 && lower == "sept")) return i + 1;
    }
    return 0;
}

static bool is_valid_date(int year, int month, int day) {
    if (year < 1 || month < 1 || month > 12 || day < 1) return false;
    static const int days_in_month[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return day <= days_in_month[month - 1] + ((month == 2 && leap) ? 1 : 0);
}

// Converts the first date found in the text to ISO 8601 (YYYY-MM-DD).
// Recognised forms, with "/", "-" or "." as the separator:
//   2024-03-05, 2024/3/5, 2024-03-05T09:30:00Z     year first
//   05/03/2024, 5.3.2024                           day first; month first only
//                                                  when the second number is over 12
//   5 March 2024, 5th Mar 2024, 5 of March, 2024   day and month name
//   March 5, 2024, Mar 5th 2024                    month name and day
// Text that holds no valid date in one of these forms ("3 days ago", "ASAP")
// is returned unchanged apart from whitespace clean-up.
std::string standardize_date(const std::string& date) {
    static const std::regex year_first(R"((?:^|[^0-9])(\d{4})[-/.](\d{1,2})[-/.](\d{1,2})(?![0-9]))");
    static const std::regex year_last(R"((?:^|[^0-9])(\d{1,2})[-/.](\d{1,2})[-/.](\d{4})(?![0-9]))");
    static const std::regex day_month_name(
        R"((?:^|[^0-9])(\d{1,2})(?:st|nd|rd|th)?[ ]+(?:of[ ]+)?([A-Za-z]+)\.?,?[ ]+(\d{4})(?![0-9]))");
    static const std::regex month_name_day(
        R"(([A-Za-z]+)\.?[ ]+(\d{1,2})(?:st|nd|rd|th)?,?[ ]+(\d{4})(?![0-9]))");

    const std::string text = clean_text(date);
    std::smatch match;
    int year = 0, month = 0, day = 0;

    if (std::regex_search(text, match, year_first)) {
        year = std::stoi(match[1]);
        month = std::stoi(match[2]);
        day = std::stoi(match[3]);
    } else if (std::regex_search(text, match, year_last)) {
        day = std::stoi(match[1]);
        month = std::stoi(match[2]);
        year = std::stoi(match[3]);
        if (month > 12 && day <= 12) std::swap(day, month);
    } else if (std::regex_search(text, match, day_month_name) && month_from_name(match[2]) != 0) {
        day = std::stoi(match[1]);
        month = month_from_name(match[2]);
        year = std::stoi(match[3]);
    } else if (std::regex_search(text, match, month_name_day) && month_from_name(match[1]) != 0) {
        month = month_from_name(match[1]);
        day = std::stoi(match[2]);
        year = std::stoi(match[3]);
    }

    if (!is_valid_date(year, month, day)) return text;
    char buffer[40];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d", year, month, day);
    return buffer;
}

// Checks the common "local@domain" form of RFC 5322 addresses: dots, plus
// signs, hyphens and the other unquoted special characters in the local part,
// and a domain of two or more labels ending in an alphabetic top-level
// domain. Quoted local parts and IP address literals are deliberately
// rejected; they do not occur in job adverts.
bool validate_email(const std::string& email) {
    const size_t at = email.find('@');
    if (at == std::string::npos || at != email.rfind('@')) return false;
    const std::string local = email.substr(0, at);
    const std::string domain = email.substr(at + 1);
    if (local.empty() || local.size() > 64 || domain.empty() || email.size() > 254) return false;

    static const std::string specials = "!#$%&'*+/=?^_`{|}~-";
    if (local.front() == '.' || local.back() == '.' || local.find("..") != std::string::npos) return false;
    for (char c : local) {
        if (!is_ascii_alpha(c) && !is_ascii_digit(c) && c != '.' && specials.find(c) == std::string::npos) {
            return false;
        }
    }

    int labels = 0;
    size_t begin = 0;
    std::string label;
    while (begin <= domain.size()) {
        size_t end = domain.find('.', begin);
        if (end == std::string::npos) end = domain.size();
        label = domain.substr(begin, end - begin);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        for (char c : label) {
            if (!is_ascii_alpha(c) && !is_ascii_digit(c) && c != '-') return false;
        }
        ++labels;
        begin = end + 1;
    }
    if (labels < 2 || label.size() < 2) return false;
    return std::all_of(label.begin(), label.end(), is_ascii_alpha);
}

// ---------------------------------------------------------------------------
// HTML parsing
// ---------------------------------------------------------------------------

static const xmlChar* xml_str(const std::string& text) {
    return reinterpret_cast<const xmlChar*>(text.c_str());
}

// XPath test for "the class attribute contains this class name", so that
// class="job-listing featured" matches as well as class="job-listing".
static std::string with_class(const std::string& element, const std::string& class_name) {
    return element + "[contains(concat(' ', normalize-space(@class), ' '), ' " + class_name + " ')]";
}

// Adjust these XPath expressions based on the actual structure of the website.
// The field expressions start with "." so they are evaluated relative to one
// job listing node, not to the whole document.
const std::string job_listing_xpath = with_class("//div", "job-listing");
const std::string title_xpath = with_class(".//h2", "job-title");
const std::string location_xpath = with_class(".//span", "job-location");
const std::string salary_xpath = with_class(".//span", "job-salary");
const std::string date_posted_xpath = with_class(".//span", "date-posted");
const std::string due_date_xpath = with_class(".//span", "due-date");
const std::string email_xpath = with_class(".//a", "email-address");
const std::string application_xpath = with_class(".//a", "application-link");

// First node matching an XPath expression evaluated relative to `scope`, or
// nullptr. The node belongs to the document, so it stays valid after the
// XPath result object is freed here.
static xmlNodePtr find_first(xmlXPathContextPtr context, xmlNodePtr scope, const std::string& xpath) {
    XPathObjectPtr result(xmlXPathNodeEval(scope, xml_str(xpath), context));
    if (!result || xmlXPathNodeSetIsEmpty(result->nodesetval)) return nullptr;
    return result->nodesetval->nodeTab[0];
}

static std::string node_text(xmlNodePtr node) {
    if (!node) return "";
    xmlChar* content = xmlNodeGetContent(node);
    if (!content) return "";
    std::string text = clean_text(reinterpret_cast<const char*>(content));
    xmlFree(content);
    return text;
}

static std::string node_attribute(xmlNodePtr node, const char* name) {
    if (!node) return "";
    xmlChar* value = xmlGetProp(node, reinterpret_cast<const xmlChar*>(name));
    if (!value) return "";
    std::string text = trim(reinterpret_cast<const char*>(value));
    xmlFree(value);
    return text;
}

// The email address of a listing: taken from a mailto: href when there is
// one, otherwise from the link text. Returns an empty string if neither holds
// a valid address.
static std::string extract_email(xmlNodePtr node) {
    const std::string href = node_attribute(node, "href");
    if (href.size() > 7 && to_lower(href.substr(0, 7)) == "mailto:") {
        std::string address = href.substr(7);
        address = trim(address.substr(0, address.find('?')));  // drop "?subject=..." parameters
        if (validate_email(address)) return address;
    }
    const std::string text = node_text(node);
    return validate_email(text) ? text : "";
}

std::vector<JobInfo> parse_html(htmlDocPtr doc, const std::string& page_url) {
    std::vector<JobInfo> jobs;

    XPathContextPtr context(xmlXPathNewContext(doc));
    if (!context) {
        log_error("Failed to create XPath context for " + page_url);
        return jobs;
    }

    XPathObjectPtr listings(xmlXPathEvalExpression(xml_str(job_listing_xpath), context.get()));
    if (!listings) {
        log_error("Failed to evaluate XPath expression for " + page_url);
        return jobs;
    }
    if (xmlXPathNodeSetIsEmpty(listings->nodesetval)) return jobs;

    const xmlNodeSetPtr nodeset = listings->nodesetval;
    for (int i = 0; i < nodeset->nodeNr; i++) {
        const xmlNodePtr listing = nodeset->nodeTab[i];
        JobInfo job;

        job.title = node_text(find_first(context.get(), listing, title_xpath));
        if (job.title.empty()) continue;  // not a usable listing; title is NOT NULL in the schema
        job.location = node_text(find_first(context.get(), listing, location_xpath));
        job.salary = node_text(find_first(context.get(), listing, salary_xpath));
        job.datePosted = standardize_date(node_text(find_first(context.get(), listing, date_posted_xpath)));
        job.dueDate = standardize_date(node_text(find_first(context.get(), listing, due_date_xpath)));
        job.emailAddress = extract_email(find_first(context.get(), listing, email_xpath));
        job.applicationLink = make_absolute_url(
            page_url, node_attribute(find_first(context.get(), listing, application_xpath), "href"));

        jobs.push_back(std::move(job));
    }
    return jobs;
}

// Every http or https link on the page as an absolute URL.
std::vector<std::string> extract_links(htmlDocPtr doc, const std::string& page_url) {
    std::vector<std::string> links;

    XPathContextPtr context(xmlXPathNewContext(doc));
    if (!context) {
        log_error("Failed to create XPath context for link extraction on " + page_url);
        return links;
    }

    XPathObjectPtr anchors(xmlXPathEvalExpression(xml_str("//a[@href]"), context.get()));
    if (!anchors) {
        log_error("Failed to evaluate XPath expression for link extraction on " + page_url);
        return links;
    }
    if (xmlXPathNodeSetIsEmpty(anchors->nodesetval)) return links;

    const xmlNodeSetPtr nodeset = anchors->nodesetval;
    for (int i = 0; i < nodeset->nodeNr; i++) {
        std::string link = make_absolute_url(page_url, node_attribute(nodeset->nodeTab[i], "href"));
        if (!link.empty()) links.push_back(std::move(link));
    }
    return links;
}

// ---------------------------------------------------------------------------
// HTTP plumbing
// ---------------------------------------------------------------------------

static size_t WriteCallback(char* contents, size_t size, size_t nmemb, void* userdata) {
    std::string* output = static_cast<std::string*>(userdata);
    const size_t total_size = size * nmemb;
    if (output->size() + total_size > max_body_bytes) return 0;  // aborts the transfer
    output->append(contents, total_size);
    return total_size;
}

// Lets a transfer in progress be abandoned as soon as a shutdown is requested.
static int ProgressCallback(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return stop_requested.load() ? 1 : 0;
}

static void configure_curl(CURL* curl) {
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, config.user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(config.timeout_s));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);  // redirects go back through the queue
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);        // required for multithreaded use
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, ProgressCallback);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
}

// Blocks until this thread may send the next request. All threads share one
// schedule, so the site never sees requests closer together than the delay.
// Returns false if a shutdown was requested while waiting.
static bool wait_for_request_slot() {
    std::chrono::steady_clock::time_point slot;
    {
        std::lock_guard<std::mutex> lock(rate_mutex);
        slot = std::max(std::chrono::steady_clock::now(), next_request_time);
        next_request_time = slot + request_delay;
    }
    return sleep_until_or_stop(slot);
}

static bool is_transient(CURLcode code) {
    switch (code) {
        case CURLE_WRITE_ERROR:            // body larger than max_body_bytes
        case CURLE_ABORTED_BY_CALLBACK:    // shutdown
        case CURLE_URL_MALFORMAT:
        case CURLE_UNSUPPORTED_PROTOCOL:
        case CURLE_TOO_MANY_REDIRECTS:
            return false;
        default:
            return true;
    }
}

static bool is_html(const std::string& content_type) {
    const std::string lower = to_lower(content_type);
    return lower.empty() || lower.compare(0, 9, "text/html") == 0 ||
           lower.compare(0, 21, "application/xhtml+xml") == 0;
}

// "text/html; charset=ISO-8859-2" gives "ISO-8859-2"; empty if there is none.
static std::string charset_from_content_type(const std::string& content_type) {
    const size_t pos = to_lower(content_type).find("charset=");
    if (pos == std::string::npos) return "";
    std::string charset = content_type.substr(pos + 8);
    charset = charset.substr(0, charset.find(';'));
    charset.erase(std::remove(charset.begin(), charset.end(), '"'), charset.end());
    return trim(charset);
}

// ---------------------------------------------------------------------------
// robots.txt (RFC 9309)
// ---------------------------------------------------------------------------

// The product token of a user agent string: "mwsv3/3.0 (+url)" gives "mwsv3".
static std::string agent_token(const std::string& user_agent) {
    size_t end = 0;
    while (end < user_agent.size() && user_agent[end] != '/' && !is_space(user_agent[end])) ++end;
    return to_lower(user_agent.substr(0, end));
}

// Parses robots.txt and returns the rules that apply to this crawler: the
// groups naming its own product token if there are any, otherwise the
// "User-agent: *" groups. An Allow or Disallow line with an empty value
// matches nothing, so "Disallow:" on its own allows everything.
RobotsRules parse_robots_txt(const std::string& content, const std::string& product_token) {
    RobotsRules star, specific;
    bool have_specific = false;
    bool in_star = false, in_specific = false, last_was_agent = false;
    const std::string token = to_lower(product_token);

    std::istringstream stream(content);
    std::string line;
    bool first_line = true;
    while (std::getline(stream, line)) {
        if (first_line && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);  // UTF-8 BOM
        first_line = false;

        const size_t comment = line.find('#');
        if (comment != std::string::npos) line.erase(comment);
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string field = to_lower(trim(line.substr(0, colon)));
        const std::string value = trim(line.substr(colon + 1));

        if (field == "user-agent") {
            // Consecutive User-agent lines share one group of rules.
            if (!last_was_agent) in_star = in_specific = false;
            last_was_agent = true;
            const std::string agent = to_lower(value);
            if (agent == "*") {
                in_star = true;
            } else if (!token.empty() && agent == token) {
                in_specific = true;
                have_specific = true;
            }
        } else if (field == "allow" || field == "disallow") {
            last_was_agent = false;
            if (value.empty()) continue;
            const RobotsRule rule{field == "allow", value};
            if (in_star) star.rules.push_back(rule);
            if (in_specific) specific.rules.push_back(rule);
        } else if (field == "crawl-delay") {
            last_was_agent = false;
            char* end = nullptr;
            const double seconds = std::strtod(value.c_str(), &end);
            if (end == value.c_str() || !std::isfinite(seconds) || seconds < 0) continue;
            const long delay_ms = static_cast<long>(std::min(seconds, 86400.0) * 1000.0);
            if (in_star) star.crawl_delay_ms = delay_ms;
            if (in_specific) specific.crawl_delay_ms = delay_ms;
        }
    }
    return have_specific ? specific : star;
}

// True if a robots.txt path pattern matches the given path. A pattern matches
// any path it is a prefix of; "*" matches any run of characters and a
// trailing "$" anchors the pattern to the end of the path.
static bool robots_pattern_matches(std::string pattern, const std::string& path) {
    if (!pattern.empty() && pattern.back() == '$') {
        pattern.pop_back();
    } else {
        pattern += '*';
    }

    size_t p = 0, s = 0, star = std::string::npos, mark = 0;
    while (s < path.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            mark = s;
        } else if (p < pattern.size() && pattern[p] == path[s]) {
            ++p;
            ++s;
        } else if (star != std::string::npos) {
            p = star + 1;
            s = ++mark;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

// Applies the parsed robots.txt rules to the path of a URL. The longest
// matching pattern decides; Allow wins a tie. No matching rule means allowed.
// Reads robots_rules only, which no thread modifies once the workers run.
bool is_allowed(const std::string& url) {
    const std::string path = url_path_and_query(url);
    bool allowed = true;
    size_t best_length = 0;
    for (const RobotsRule& rule : robots_rules.rules) {
        if (!robots_pattern_matches(rule.pattern, path)) continue;
        if (rule.pattern.size() > best_length || (rule.pattern.size() == best_length && rule.allow)) {
            best_length = rule.pattern.size();
            allowed = rule.allow;
        }
    }
    return allowed;
}

// Fetches and parses robots.txt for the start origin. Called once from main()
// before any worker thread exists. A 2xx answer is parsed; a 4xx answer means
// there are no restrictions. If the file cannot be fetched at all (network
// error or 5xx after all retries) the function returns false and the crawl is
// not started, because the site's rules are unknown.
bool fetch_robots_txt() {
    CurlEasyPtr curl(curl_easy_init());
    if (!curl) {
        log_error("Failed to initialize curl for robots.txt");
        return false;
    }

    const std::string robots_url = start_origin + "/robots.txt";
    std::string body;
    configure_curl(curl.get());
    curl_easy_setopt(curl.get(), CURLOPT_URL, robots_url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_MAXREDIRS, 5L);

    std::string reason;
    for (int attempt = 1; attempt <= config.max_retries; ++attempt) {
        if (!wait_for_request_slot()) return false;
        body.clear();
        const CURLcode res = curl_easy_perform(curl.get());
        if (stop_requested.load()) return false;

        long status = 0;
        if (res == CURLE_OK) curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
        if (res == CURLE_OK && status >= 200 && status < 300) {
            robots_rules = parse_robots_txt(body, agent_token(config.user_agent));
            return true;
        }
        if (res == CURLE_OK && status >= 400 && status < 500) {
            robots_rules = RobotsRules{};
            return true;
        }

        reason = res == CURLE_OK ? "HTTP " + std::to_string(status) : curl_easy_strerror(res);
        if (res != CURLE_OK && !is_transient(res)) break;
        if (attempt < config.max_retries &&
            !sleep_until_or_stop(std::chrono::steady_clock::now() + std::chrono::milliseconds(500 * attempt))) {
            return false;
        }
    }
    log_error("Could not fetch " + robots_url + " (" + reason + "); not crawling without it");
    return false;
}

// ---------------------------------------------------------------------------
// Work queue
// ---------------------------------------------------------------------------

// Adds a URL to the work queue unless it is deeper than the limit, outside
// the start origin, disallowed by robots.txt or seen before. This is the only
// place URLs enter the queue, so each URL is fetched at most once. A URL keeps
// the depth at which it was first discovered. Returns true if it was queued.
bool enqueue_url(const std::string& url, int depth) {
    if (depth > config.max_depth) return false;
    const std::string normalized = normalize_url(url);
    if (normalized.empty() || url_origin(normalized) != start_origin) return false;

    std::lock_guard<std::mutex> lock(url_mutex);
    if (config.max_pages > 0 && pages_queued >= config.max_pages) return false;
    if (!visited_urls.insert(normalized).second) return false;
    if (!is_allowed(normalized)) {
        ++robots_skipped;
        return false;
    }
    url_queue.push({normalized, depth});
    ++pages_queued;
    url_cv.notify_one();
    return true;
}

void worker(int id) {
    CurlEasyPtr curl(curl_easy_init());
    if (!curl) {
        log_error("Failed to initialize curl in worker " + std::to_string(id));
        return;
    }
    configure_curl(curl.get());

    while (true) {
        std::pair<std::string, int> url_pair;
        {
            std::unique_lock<std::mutex> lock(url_mutex);
            // Wait while the queue is empty but another worker is still
            // processing a page that may add links. The crawl is complete when
            // the queue is empty and nothing is in flight. The timed wait lets
            // the stop flag, which is set from a signal handler and therefore
            // cannot notify the condition variable, be noticed promptly.
            while (url_queue.empty() && in_flight > 0 && !stop_requested.load()) {
                url_cv.wait_for(lock, std::chrono::milliseconds(100));
            }
            if (stop_requested.load() || url_queue.empty()) break;
            url_pair = std::move(url_queue.front());
            url_queue.pop();
            ++in_flight;
        }

        scrape_url(curl.get(), url_pair.first, url_pair.second, config.max_retries);

        {
            std::lock_guard<std::mutex> lock(url_mutex);
            --in_flight;
            if (in_flight == 0 && url_queue.empty()) url_cv.notify_all();  // done: release the waiters
        }
    }
}

// ---------------------------------------------------------------------------
// Fetching and processing one page
// ---------------------------------------------------------------------------

void scrape_url(CURL* curl, const std::string& url, int depth, int max_retries) {
    std::string html_content;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &html_content);
    const std::string prefix = "[depth " + std::to_string(depth) + "] ";

    for (int attempt = 1; attempt <= max_retries; ++attempt) {
        if (!wait_for_request_slot()) return;
        html_content.clear();  // a failed attempt may have left a partial body behind
        const CURLcode res = curl_easy_perform(curl);
        if (stop_requested.load()) return;

        long status = 0;
        if (res == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

        if (res == CURLE_OK && status >= 200 && status < 300) {
            char* header = nullptr;
            curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &header);
            const std::string content_type = header ? header : "";
            if (!is_html(content_type)) {
                report(prefix + url + " skipped (" + content_type + ")");
                return;
            }
            if (html_content.empty()) {
                report(prefix + url + " skipped (empty response)");
                return;
            }

            const std::string charset = charset_from_content_type(content_type);
            XmlDocPtr doc(htmlReadMemory(html_content.data(), static_cast<int>(html_content.size()),
                                         url.c_str(), charset.empty() ? nullptr : charset.c_str(),
                                         HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING |
                                             HTML_PARSE_NONET));
            if (!doc) {
                log_error("Failed to parse HTML from " + url);
                return;
            }

            const std::vector<JobInfo> jobs = parse_html(doc.get(), url);
            save_to_db(url, jobs);
            ++pages_fetched;
            report(prefix + url + " (" + std::to_string(jobs.size()) + " job listings)");

            if (depth < config.max_depth) {
                for (const std::string& link : extract_links(doc.get(), url)) {
                    enqueue_url(link, depth + 1);
                }
            }
            return;
        }

        if (res == CURLE_OK && status >= 300 && status < 400) {
            // Redirects are not followed blindly: the target goes through the
            // same origin, robots.txt and visited checks as any other link.
            char* location = nullptr;
            curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &location);
            const std::string target = normalize_url(location ? location : "");
            std::string note;
            if (target.empty() || url_origin(target) != start_origin) {
                note = " (off site, not followed)";
            } else if (!is_allowed(target)) {
                note = " (disallowed by robots.txt, not followed)";
            }
            enqueue_url(target, depth);
            report(prefix + url + " redirects to " + (location ? location : "an unknown location") + note);
            return;
        }

        const std::string reason = res == CURLE_OK ? "HTTP " + std::to_string(status) : curl_easy_strerror(res);
        const bool retry = res == CURLE_OK ? (status == 429 || status >= 500) : is_transient(res);
        if (!retry || attempt == max_retries) {
            log_error("Giving up on " + url + " after " + std::to_string(attempt) + " attempt(s): " + reason);
            return;
        }
        if (!sleep_until_or_stop(std::chrono::steady_clock::now() + std::chrono::milliseconds(500 * attempt))) {
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Database and log
// ---------------------------------------------------------------------------

// Caller must hold db_mutex.
static bool exec_sql(const char* sql) {
    char* message = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &message) != SQLITE_OK) {
        log_error("SQL error: " + std::string(message ? message : "unknown error"));
        sqlite3_free(message);
        return false;
    }
    return true;
}

// Binds a text column; an empty string is stored as NULL. SQLITE_TRANSIENT
// makes SQLite take its own copy, so the bound string may go away afterwards.
static void bind_text(int index, const std::string& value) {
    if (value.empty()) {
        sqlite3_bind_null(insert_stmt, index);
    } else {
        sqlite3_bind_text(insert_stmt, index, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
    }
}

// Opens the error log and the database, creates the table and prepares the
// insert statement. Called once from main() before the workers start.
bool initialize_db_and_log() {
    {
        std::lock_guard<std::mutex> lock(file_mutex);
        error_log.open(config.log_path, std::ios::app);
        if (!error_log.is_open()) {
            std::cerr << "Unable to open error log file " << config.log_path
                      << "; errors go to standard error instead" << std::endl;
        }
    }

    std::lock_guard<std::mutex> lock(db_mutex);
    if (sqlite3_open(config.db_path.c_str(), &db) != SQLITE_OK) {
        log_error("Cannot open database " + config.db_path + ": " + std::string(sqlite3_errmsg(db)));
        sqlite3_close(db);
        db = nullptr;
        return false;
    }
    sqlite3_busy_timeout(db, 5000);

    const char* create_sql = "CREATE TABLE IF NOT EXISTS jobs ("
                             "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                             "title TEXT NOT NULL,"
                             "location TEXT,"
                             "salary TEXT,"
                             "date_posted TEXT,"
                             "due_date TEXT,"
                             "email_address TEXT,"
                             "application_link TEXT,"
                             "source_url TEXT NOT NULL,"
                             "scraped_at TEXT NOT NULL);";
    if (!exec_sql(create_sql)) return false;

    const char* insert_sql = "INSERT INTO jobs (title, location, salary, date_posted, due_date, "
                             "email_address, application_link, source_url, scraped_at) "
                             "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);";
    if (sqlite3_prepare_v2(db, insert_sql, -1, &insert_stmt, nullptr) != SQLITE_OK) {
        log_error("Failed to prepare insert statement: " + std::string(sqlite3_errmsg(db)));
        return false;
    }
    return true;
}

void cleanup_db_and_log() {
    {
        std::lock_guard<std::mutex> lock(db_mutex);
        sqlite3_finalize(insert_stmt);
        insert_stmt = nullptr;
        sqlite3_close(db);
        db = nullptr;
    }
    std::lock_guard<std::mutex> lock(file_mutex);
    if (error_log.is_open()) error_log.close();
}

// Stores the listings of one page in a single transaction: either all of
// them are saved or, after an error, none.
void save_to_db(const std::string& url, const std::vector<JobInfo>& jobs) {
    if (jobs.empty()) return;
    const std::string scraped_at = format_time("%Y-%m-%dT%H:%M:%SZ", true);

    std::lock_guard<std::mutex> lock(db_mutex);
    if (!db || !insert_stmt) return;
    if (!exec_sql("BEGIN IMMEDIATE;")) return;

    bool ok = true;
    for (const auto& job : jobs) {
        sqlite3_reset(insert_stmt);
        bind_text(1, job.title);
        bind_text(2, job.location);
        bind_text(3, job.salary);
        bind_text(4, job.datePosted);
        bind_text(5, job.dueDate);
        bind_text(6, job.emailAddress);
        bind_text(7, job.applicationLink);
        bind_text(8, url);
        bind_text(9, scraped_at);
        if (sqlite3_step(insert_stmt) != SQLITE_DONE) {
            log_error("SQL error while saving jobs from " + url + ": " + std::string(sqlite3_errmsg(db)));
            ok = false;
            break;
        }
    }
    sqlite3_reset(insert_stmt);
    sqlite3_clear_bindings(insert_stmt);

    if (ok && exec_sql("COMMIT;")) {
        jobs_saved += static_cast<long>(jobs.size());
    } else {
        exec_sql("ROLLBACK;");
    }
}

// ---------------------------------------------------------------------------
// Signals
// ---------------------------------------------------------------------------

// Only sets flags, which is all a signal handler may safely do. The workers
// poll stop_requested and main() performs the actual shutdown.
void signal_handler(int signal_num) {
    stop_signal = signal_num;
    stop_requested.store(true);
}

static void install_signal_handlers() {
    struct sigaction action {};
    action.sa_handler = signal_handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESETHAND;  // a second signal terminates the process immediately
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    std::signal(SIGPIPE, SIG_IGN);
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

static void print_usage(const char* program) {
    const Config defaults;
    std::cout
        << "Usage: " << program << " [options] START_URL\n"
        << "\n"
        << "Crawls the website at START_URL (http or https), extracts job listings and\n"
        << "stores them in a SQLite database. The crawl never leaves the origin of\n"
        << "START_URL and obeys its robots.txt.\n"
        << "\n"
        << "Options:\n"
        << "  -t, --threads N       worker threads (default " << defaults.max_threads << ")\n"
        << "  -d, --depth N         maximum link depth, start URL is depth 0 (default " << defaults.max_depth << ")\n"
        << "  -o, --db FILE         SQLite database to write to (default " << defaults.db_path << ")\n"
        << "  -l, --log FILE        error log file (default " << defaults.log_path << ")\n"
        << "  -w, --delay-ms N      minimum time between two requests in milliseconds (default "
        << defaults.delay_ms << ")\n"
        << "  -T, --timeout N       per-request timeout in seconds (default " << defaults.timeout_s << ")\n"
        << "  -r, --retries N       attempts per URL before giving up (default " << defaults.max_retries << ")\n"
        << "  -m, --max-pages N     stop queueing after N pages, 0 for no limit (default " << defaults.max_pages << ")\n"
        << "  -u, --user-agent STR  User-Agent header (default \"" << defaults.user_agent << "\")\n"
        << "  -q, --quiet           do not print a line per page\n"
        << "  -h, --help            show this help\n";
}

static bool parse_number(const char* text, long min, long max, long& out) {
    errno = 0;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value < min || value > max) return false;
    out = value;
    return true;
}

// Returns -1 to continue, otherwise the exit code to stop with.
static int parse_arguments(int argc, char* argv[]) {
    static const option long_options[] = {
        {"threads", required_argument, nullptr, 't'}, {"depth", required_argument, nullptr, 'd'},
        {"db", required_argument, nullptr, 'o'},      {"log", required_argument, nullptr, 'l'},
        {"delay-ms", required_argument, nullptr, 'w'}, {"timeout", required_argument, nullptr, 'T'},
        {"retries", required_argument, nullptr, 'r'}, {"max-pages", required_argument, nullptr, 'm'},
        {"user-agent", required_argument, nullptr, 'u'}, {"quiet", no_argument, nullptr, 'q'},
        {"help", no_argument, nullptr, 'h'},          {nullptr, 0, nullptr, 0}};

    int option_char;
    while ((option_char = getopt_long(argc, argv, "t:d:o:l:w:T:r:m:u:qh", long_options, nullptr)) != -1) {
        long number = 0;
        bool valid = true;
        switch (option_char) {
            case 't': valid = parse_number(optarg, 1, 256, number); config.max_threads = static_cast<int>(number); break;
            case 'd': valid = parse_number(optarg, 0, 1000, number); config.max_depth = static_cast<int>(number); break;
            case 'w': valid = parse_number(optarg, 0, 3600000, number); config.delay_ms = static_cast<int>(number); break;
            case 'T': valid = parse_number(optarg, 1, 3600, number); config.timeout_s = static_cast<int>(number); break;
            case 'r': valid = parse_number(optarg, 1, 20, number); config.max_retries = static_cast<int>(number); break;
            case 'm': valid = parse_number(optarg, 0, 1000000000L, number); config.max_pages = number; break;
            case 'o': config.db_path = optarg; break;
            case 'l': config.log_path = optarg; break;
            case 'u': config.user_agent = optarg; break;
            case 'q': config.quiet = true; break;
            case 'h': print_usage(argv[0]); return 0;
            default: valid = false; break;  // getopt_long has already printed a message
        }
        if (!valid) {
            if (option_char != '?') {
                std::cerr << argv[0] << ": invalid value '" << optarg << "' for option -"
                          << static_cast<char>(option_char) << "\n";
            }
            std::cerr << "Try '" << argv[0] << " --help' for more information.\n";
            return 2;
        }
    }

    if (optind + 1 != argc) {
        std::cerr << argv[0] << ": expected exactly one START_URL\n"
                  << "Try '" << argv[0] << " --help' for more information.\n";
        return 2;
    }
    config.start_url = argv[optind];
    if (config.db_path.empty() || config.log_path.empty() || trim(config.user_agent).empty()) {
        std::cerr << argv[0] << ": --db, --log and --user-agent must not be empty\n";
        return 2;
    }
    return -1;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char* argv[]) {
    const int early_exit = parse_arguments(argc, argv);
    if (early_exit != -1) return early_exit;

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        std::cerr << "Failed to initialize libcurl" << std::endl;
        return 1;
    }
    xmlInitParser();

    int exit_code = 0;
    bool crawled = false;
    const std::string start = normalize_url(config.start_url);
    start_origin = url_origin(start);
    request_delay = std::chrono::milliseconds(config.delay_ms);
    next_request_time = std::chrono::steady_clock::now();

    if (start.empty()) {
        std::cerr << "Invalid start URL (it must be an absolute http or https URL): " << config.start_url << std::endl;
        exit_code = 2;
    } else if (!initialize_db_and_log()) {
        std::cerr << "Could not open the database " << config.db_path << std::endl;
        exit_code = 1;
    } else {
        install_signal_handlers();

        if (!fetch_robots_txt()) {
            if (!stop_requested.load()) {
                std::cerr << "Could not fetch robots.txt from " << start_origin << "; see " << config.log_path
                          << std::endl;
                exit_code = 1;
            }
        } else {
            // A Crawl-delay in robots.txt only ever slows the crawl down.
            request_delay = std::max(request_delay, std::chrono::milliseconds(robots_rules.crawl_delay_ms));

            if (!enqueue_url(start, 0)) {
                std::cerr << "The start URL is disallowed by robots.txt: " << start << std::endl;
                exit_code = 1;
            } else {
                std::vector<std::thread> threads;
                for (int i = 0; i < config.max_threads; ++i) {
                    threads.emplace_back(worker, i);
                }
                for (auto& thread : threads) {
                    thread.join();
                }
                crawled = true;
                if (pages_fetched.load() == 0 && !stop_requested.load()) exit_code = 1;
            }
        }
    }

    cleanup_db_and_log();
    xmlCleanupParser();
    curl_global_cleanup();

    if (crawled) {
        std::cout << (stop_requested.load() ? "Interrupted: " : "Finished: ") << pages_fetched.load()
                  << " pages fetched, " << jobs_saved.load() << " job listings saved to " << config.db_path << ", "
                  << robots_skipped.load() << " URLs skipped because of robots.txt, " << errors_logged.load()
                  << " errors logged to " << config.log_path << std::endl;
    }
    if (stop_requested.load()) return 128 + static_cast<int>(stop_signal);
    return exit_code;
}
