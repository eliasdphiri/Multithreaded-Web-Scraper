// Unit tests for the pure helper functions of mwsv3.cpp.
// Author: Elias Dan Phiri
//
// The scraper is a single source file, so the tests include it directly with
// its main() renamed. Build and run with "make test".

#define main scraper_main
#include "../mwsv3.cpp"
#undef main

static int failures = 0;
static int checks = 0;

#define CHECK_EQ(actual, expected)                                                        \
    do {                                                                                  \
        ++checks;                                                                         \
        const auto actual_value = (actual);                                               \
        const auto expected_value = (expected);                                           \
        if (!(actual_value == expected_value)) {                                          \
            ++failures;                                                                   \
            std::cerr << __FILE__ << ":" << __LINE__ << ": " << #actual << "\n  expected: " \
                      << expected_value << "\n  actual:   " << actual_value << std::endl;   \
        }                                                                                 \
    } while (false)

static void test_validate_email() {
    for (const char* address : {"jane@example.com", "jane.doe@example.com", "first.last+jobs@mail.example.co.uk",
                                "hr-team@my-company.org", "a_b@sub.domain.example.io", "x@y.zz",
                                "o'brien@example.ie", "CAREERS@EXAMPLE.COM"}) {
        CHECK_EQ(std::string(address) + (validate_email(address) ? " valid" : " invalid"),
                 std::string(address) + " valid");
    }
    for (const char* address : {"", "plain", "@example.com", "jane@", "a@b", "a@@b.com", "a@b@c.com", ".a@b.com",
                                "a.@b.com", "a..b@c.com", "a@-b.com", "a@b-.com", "a@b..com", "a@b.c", "a b@c.com",
                                "a@b.c0m", "a@.com", "Jane Doe <jane@example.com>"}) {
        CHECK_EQ(std::string(address) + (validate_email(address) ? " valid" : " invalid"),
                 std::string(address) + " invalid");
    }
}

static void test_standardize_date() {
    CHECK_EQ(standardize_date("05/03/2024"), std::string("2024-03-05"));
    CHECK_EQ(standardize_date("5/3/2024"), std::string("2024-03-05"));
    CHECK_EQ(standardize_date("05-03-2024"), std::string("2024-03-05"));
    CHECK_EQ(standardize_date("15.06.2024"), std::string("2024-06-15"));
    CHECK_EQ(standardize_date("12/25/2024"), std::string("2024-12-25"));  // only valid month first
    CHECK_EQ(standardize_date("2024-03-05"), std::string("2024-03-05"));
    CHECK_EQ(standardize_date("2024/3/5"), std::string("2024-03-05"));
    CHECK_EQ(standardize_date("2024-03-05T09:30:00Z"), std::string("2024-03-05"));
    CHECK_EQ(standardize_date("5 March 2024"), std::string("2024-03-05"));
    CHECK_EQ(standardize_date("5th Mar 2024"), std::string("2024-03-05"));
    CHECK_EQ(standardize_date("21st of September, 2024"), std::string("2024-09-21"));
    CHECK_EQ(standardize_date("March 5, 2024"), std::string("2024-03-05"));
    CHECK_EQ(standardize_date("Sept. 3rd 2024"), std::string("2024-09-03"));
    CHECK_EQ(standardize_date("  Posted on:\n Dec 31, 2023 "), std::string("2023-12-31"));
    CHECK_EQ(standardize_date("Closing date: 29/02/2024"), std::string("2024-02-29"));  // leap year
    CHECK_EQ(standardize_date("29/02/2023"), std::string("29/02/2023"));                // not a date
    CHECK_EQ(standardize_date("31/04/2024"), std::string("31/04/2024"));
    CHECK_EQ(standardize_date("Smarch 5, 2024"), std::string("Smarch 5, 2024"));
    CHECK_EQ(standardize_date("  3 days   ago "), std::string("3 days ago"));
    CHECK_EQ(standardize_date("ASAP"), std::string("ASAP"));
    CHECK_EQ(standardize_date(""), std::string(""));
}

static void test_urls() {
    const std::string base = "http://example.com/jobs/list/page.html?p=1#top";
    CHECK_EQ(make_absolute_url(base, "other.html"), std::string("http://example.com/jobs/list/other.html"));
    CHECK_EQ(make_absolute_url(base, "/root.html"), std::string("http://example.com/root.html"));
    CHECK_EQ(make_absolute_url(base, "../up.html"), std::string("http://example.com/jobs/up.html"));
    CHECK_EQ(make_absolute_url(base, "../../../../up.html"), std::string("http://example.com/up.html"));
    CHECK_EQ(make_absolute_url(base, "./a/./b/../c.html"), std::string("http://example.com/jobs/list/a/c.html"));
    CHECK_EQ(make_absolute_url(base, "?p=2"), std::string("http://example.com/jobs/list/page.html?p=2"));
    CHECK_EQ(make_absolute_url(base, "#apply"), std::string("http://example.com/jobs/list/page.html?p=1#apply"));
    CHECK_EQ(make_absolute_url(base, "#"), std::string("http://example.com/jobs/list/page.html?p=1"));
    CHECK_EQ(normalize_url(make_absolute_url(base, "#apply")), std::string("http://example.com/jobs/list/page.html?p=1"));
    CHECK_EQ(make_absolute_url("http://example.com/dir/", "."), std::string("http://example.com/dir/"));
    CHECK_EQ(make_absolute_url("http://example.com/dir/page.html", ".."), std::string("http://example.com/"));
    CHECK_EQ(make_absolute_url("http://example.com", "a.html"), std::string("http://example.com/a.html"));
    CHECK_EQ(make_absolute_url(base, "//cdn.example.net/x"), std::string("http://cdn.example.net/x"));
    CHECK_EQ(make_absolute_url(base, "https://other.example.org/a?b=c"), std::string("https://other.example.org/a?b=c"));
    CHECK_EQ(make_absolute_url(base, "  spaced.html \n"), std::string("http://example.com/jobs/list/spaced.html"));
    CHECK_EQ(make_absolute_url(base, "two words.html"), std::string("http://example.com/jobs/list/two%20words.html"));
    CHECK_EQ(make_absolute_url(base, ""), std::string(""));
    CHECK_EQ(make_absolute_url(base, "   "), std::string(""));
    CHECK_EQ(make_absolute_url(base, "mailto:jobs@example.com"), std::string(""));
    CHECK_EQ(make_absolute_url(base, "javascript:void(0)"), std::string(""));
    CHECK_EQ(make_absolute_url(base, "tel:+441234567890"), std::string(""));
    CHECK_EQ(make_absolute_url(base, "ftp://example.com/file"), std::string(""));
    CHECK_EQ(make_absolute_url("", "relative.html"), std::string(""));

    CHECK_EQ(normalize_url("HTTP://Example.COM"), std::string("http://example.com/"));
    CHECK_EQ(normalize_url("http://example.com:80/a"), std::string("http://example.com/a"));
    CHECK_EQ(normalize_url("https://example.com:443/a"), std::string("https://example.com/a"));
    CHECK_EQ(normalize_url("http://example.com:8080/a"), std::string("http://example.com:8080/a"));
    CHECK_EQ(normalize_url("http://example.com/a/../b/./c.html#frag"), std::string("http://example.com/b/c.html"));
    CHECK_EQ(normalize_url("http://example.com/a?x=1#frag"), std::string("http://example.com/a?x=1"));
    CHECK_EQ(normalize_url("/just/a/path"), std::string(""));
    CHECK_EQ(normalize_url("mailto:jobs@example.com"), std::string(""));
    CHECK_EQ(normalize_url(""), std::string(""));

    CHECK_EQ(url_origin("http://example.com/a/b"), std::string("http://example.com"));
    CHECK_EQ(url_origin("http://127.0.0.1:8000/a"), std::string("http://127.0.0.1:8000"));
    CHECK_EQ(url_origin("https://example.com:443/"), std::string("https://example.com"));
    CHECK_EQ(url_path_and_query("http://example.com"), std::string("/"));
    CHECK_EQ(url_path_and_query("http://example.com/a/b.html?x=1&y=2"), std::string("/a/b.html?x=1&y=2"));
}

static void test_robots() {
    const std::string robots =
        "\xEF\xBB\xBF# comment line\r\n"
        "User-agent: badbot\r\n"
        "Disallow: /\r\n"
        "\r\n"
        "User-agent: *\r\n"
        "Disallow: /private/   # trailing comment\r\n"
        "Allow: /private/open.html\r\n"
        "Disallow: /*.tmp$\r\n"
        "Disallow: /search?q=\r\n"
        "Disallow:\r\n"
        "Crawl-delay: 1.5\r\n"
        "Sitemap: http://example.com/sitemap.xml\r\n";

    robots_rules = parse_robots_txt(robots, "mwsv3");
    CHECK_EQ(robots_rules.rules.size(), static_cast<size_t>(4));
    CHECK_EQ(robots_rules.crawl_delay_ms, 1500L);
    CHECK_EQ(is_allowed("http://example.com/"), true);
    CHECK_EQ(is_allowed("http://example.com/jobs/a.html"), true);
    CHECK_EQ(is_allowed("http://example.com/private/"), false);
    CHECK_EQ(is_allowed("http://example.com/private/secret.html"), false);
    CHECK_EQ(is_allowed("http://example.com/private/open.html"), true);    // longer Allow wins
    CHECK_EQ(is_allowed("http://example.com/private"), true);              // prefix does not match
    CHECK_EQ(is_allowed("http://example.com/public/private/x.html"), true);  // prefix match, not substring
    CHECK_EQ(is_allowed("http://example.com/drafts/notes.tmp"), false);
    CHECK_EQ(is_allowed("http://example.com/drafts/notes.tmp.html"), true);  // "$" anchors the end
    CHECK_EQ(is_allowed("http://example.com/search?q=cpp"), false);
    CHECK_EQ(is_allowed("http://example.com/search"), true);

    // A group that names this crawler replaces the "*" group.
    robots_rules = parse_robots_txt("User-agent: *\nDisallow: /\n\nUser-agent: MWSV3\nUser-agent: otherbot\n"
                                    "Disallow: /admin\n",
                                    "mwsv3");
    CHECK_EQ(is_allowed("http://example.com/jobs"), true);
    CHECK_EQ(is_allowed("http://example.com/admin/users"), false);

    // An empty Disallow allows everything; "Disallow: /" blocks everything.
    robots_rules = parse_robots_txt("User-agent: *\nDisallow:\n", "mwsv3");
    CHECK_EQ(is_allowed("http://example.com/anything"), true);
    robots_rules = parse_robots_txt("User-agent: *\nDisallow: /\n", "mwsv3");
    CHECK_EQ(is_allowed("http://example.com/anything"), false);
    CHECK_EQ(is_allowed("http://example.com/"), false);

    // No rules at all, and rules only for other crawlers.
    robots_rules = parse_robots_txt("", "mwsv3");
    CHECK_EQ(is_allowed("http://example.com/anything"), true);
    robots_rules = parse_robots_txt("User-agent: badbot\nDisallow: /\n", "mwsv3");
    CHECK_EQ(is_allowed("http://example.com/anything"), true);

    CHECK_EQ(agent_token("mwsv3/3.0 (+https://example.com/bot)"), std::string("mwsv3"));
    CHECK_EQ(agent_token("MyCrawler"), std::string("mycrawler"));
    robots_rules = RobotsRules{};
}

static void test_parse_html() {
    const std::string html =
        "<html><head><meta charset=\"utf-8\"></head><body>"
        "<a href=\"/next.html\">next</a> <a href=\"mailto:someone@example.com\">mail</a> <a>no href</a>"
        "<div class=\"job-listing\">"
        "  <h2 class=\"job-title\">  First\n   Job </h2>"
        "  <span class=\"job-location\">Johannesburg</span><span class=\"job-salary\">R 10,000</span>"
        "  <span class=\"date-posted\">01/02/2024</span><span class=\"due-date\">March 1, 2024</span>"
        "  <a class=\"email-address\" href=\"mailto:first.job+apply@example.co.zm?subject=Hi\">Email us</a>"
        "  <a class=\"application-link\" href=\"apply/1\">Apply now</a>"
        "</div>"
        "<div class=\"featured job-listing\">"
        "  <h2 class=\"job-title\">Second Job</h2>"
        "  <span class=\"job-location\">Remote</span>"
        "  <a class=\"email-address\">second@example.com</a>"
        "  <a class=\"application-link\" href=\"https://apply.example.org/2#form\">Apply now</a>"
        "</div>"
        "<div class=\"job-listing\"><span class=\"job-location\">No title, skipped</span></div>"
        "<div class=\"job-listing-archive\"><h2 class=\"job-title\">Not a listing</h2></div>"
        "</body></html>";

    const std::string page = "http://example.com/jobs/index.html";
    XmlDocPtr doc(htmlReadMemory(html.data(), static_cast<int>(html.size()), page.c_str(), nullptr,
                                 HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING | HTML_PARSE_NONET));
    CHECK_EQ(doc != nullptr, true);
    if (!doc) return;

    const std::vector<JobInfo> jobs = parse_html(doc.get(), page);
    CHECK_EQ(jobs.size(), static_cast<size_t>(2));
    if (jobs.size() == 2) {
        CHECK_EQ(jobs[0].title, std::string("First Job"));
        CHECK_EQ(jobs[0].location, std::string("Johannesburg"));
        CHECK_EQ(jobs[0].salary, std::string("R 10,000"));
        CHECK_EQ(jobs[0].datePosted, std::string("2024-02-01"));
        CHECK_EQ(jobs[0].dueDate, std::string("2024-03-01"));
        CHECK_EQ(jobs[0].emailAddress, std::string("first.job+apply@example.co.zm"));
        CHECK_EQ(jobs[0].applicationLink, std::string("http://example.com/jobs/apply/1"));
        CHECK_EQ(jobs[1].title, std::string("Second Job"));
        CHECK_EQ(jobs[1].location, std::string("Remote"));
        CHECK_EQ(jobs[1].salary, std::string(""));
        CHECK_EQ(jobs[1].datePosted, std::string(""));
        CHECK_EQ(jobs[1].dueDate, std::string(""));
        CHECK_EQ(jobs[1].emailAddress, std::string("second@example.com"));
        CHECK_EQ(jobs[1].applicationLink, std::string("https://apply.example.org/2#form"));
    }

    const std::vector<std::string> links = extract_links(doc.get(), page);
    CHECK_EQ(links.size(), static_cast<size_t>(3));
    if (links.size() == 3) {
        CHECK_EQ(links[0], std::string("http://example.com/next.html"));
        CHECK_EQ(links[1], std::string("http://example.com/jobs/apply/1"));
        CHECK_EQ(links[2], std::string("https://apply.example.org/2#form"));
    }
}

static void test_helpers() {
    CHECK_EQ(clean_text("  a \t\n b\xC2\xA0\xC2\xA0" "c  "), std::string("a b c"));
    CHECK_EQ(clean_text(" \n "), std::string(""));
    CHECK_EQ(charset_from_content_type("text/html; charset=ISO-8859-2"), std::string("ISO-8859-2"));
    CHECK_EQ(charset_from_content_type("text/html; Charset=\"utf-8\"; x=y"), std::string("utf-8"));
    CHECK_EQ(charset_from_content_type("text/html"), std::string(""));
    CHECK_EQ(is_html("text/html; charset=utf-8"), true);
    CHECK_EQ(is_html("Application/XHTML+XML"), true);
    CHECK_EQ(is_html(""), true);
    CHECK_EQ(is_html("application/pdf"), false);
    CHECK_EQ(is_html("text/plain"), false);
}

int main() {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    xmlInitParser();

    test_validate_email();
    test_standardize_date();
    test_urls();
    test_robots();
    test_parse_html();
    test_helpers();

    xmlCleanupParser();
    curl_global_cleanup();

    std::cout << "unit tests: " << (checks - failures) << " of " << checks << " checks passed" << std::endl;
    return failures == 0 ? 0 : 1;
}
