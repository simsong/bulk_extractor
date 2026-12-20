/****************************************************************
 * test_be3.cpp:
 * end-to-end tests
 */



#define CATCH_CONFIG_CONSOLE_WIDTH 120

#include "config.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#ifdef HAVE_SYS_RESOURCE_H
#include <sys/resource.h>
#endif
#ifdef HAVE_SIGNAL_H
#include <signal.h>
#endif
#ifndef _WIN32
#include <sys/wait.h>
#endif
#include <unistd.h>
#include <string>
#include <string_view>
#include <sstream>
#include <vector>

/* These are to eliminate compiler warnings */
#define ZLIB_CONST
#ifdef HAVE_DIAGNOSTIC_UNDEF
#  pragma GCC diagnostic ignored "-Wundef"
#endif
#ifdef HAVE_DIAGNOSTIC_CAST_QUAL
#  pragma GCC diagnostic ignored "-Wcast-qual"
#endif
#include <zlib.h>

#include "be20_api/catch.hpp"

#include "dfxml_cpp/src/dfxml_writer.h"
#include "be20_api/path_printer.h"
#include "be20_api/scanner_set.h"
#include "be20_api/utils.h"             // needs config.h

#include "test_be.h"

#include "bulk_extractor.h"
#include "bulk_extractor_logging.h"
#include "base64_forensic.h"
#include "bulk_extractor_restarter.h"
#include "bulk_extractor_scanners.h"
#include "exif_reader.h"
#include "image_process.h"
#include "jpeg_validator.h"
#include "phase1.h"
#include "sbuf_decompress.h"
#include "scan_aes.h"
#include "scan_base64.h"
#include "scan_email.h"
#include "scan_msxml.h"
#include "scan_net.h"
#include "scan_pdf.h"
#include "scan_vcard.h"
#include "scan_wordlist.h"

#include "test_be.h"

/* print and count the args */
int argv_count(const char **argv)
{
#ifdef HAVE_ADDRESS_SANITIZER
    std::cout << "[asan] ";
#endif
#ifdef HAVE_THREAD_SANITIZER
    std::cout << "[tsan] ";
#endif

    std::cout << "$ ";                  // show that we are testing with this command line
    int argc = 0;
    while(argv[argc]){
        std::cout << argv[argc++] << " ";
    }
    std::cout << std::endl;
    return argc;
}

int run_be(std::ostream &cout, std::ostream &cerr, const char **argv)
{
    RUNNING_UNDER_CATCH=true;
    auto t0 = time(0);
    int ret = bulk_extractor_main(cout, cerr, argv_count(argv), const_cast<char * const *>(argv));
    auto t  = time(0) - t0;
    if (t>10) {
        std::cout << "elapsed time: " << time(0) - t0 << "s" << std::endl;
    }
    return ret;
}

/*
 * Run BE and capture the output
 */

int run_be(std::ostream &ss, const char **argv)
{
    return run_be(ss, ss, argv);
}

TEST_CASE("diagnostic log level precedence", "[logging]")
{
    using bulk_extractor::logging::level;
    using bulk_extractor::logging::resolve_level;
    REQUIRE(resolve_level(std::nullopt, nullptr, false) == level::info);
    REQUIRE(resolve_level(std::nullopt, nullptr, true) == level::debug);
    REQUIRE(resolve_level(std::nullopt, "warning", true) == level::warning);
    REQUIRE(resolve_level(std::string("error"), "warning", true) == level::error);
    REQUIRE(resolve_level(std::string("TRACE"), nullptr, false) == level::trace);
    REQUIRE_THROWS_AS(resolve_level(std::string("verbose"), nullptr, false), std::invalid_argument);
}

TEST_CASE("diagnostic log paths and records", "[logging]")
{
    using bulk_extractor::logging::initialize;
    using bulk_extractor::logging::level;
    using bulk_extractor::logging::shutdown;
    using bulk_extractor::logging::write;

    const auto root = NamedTemporaryDirectory();
    const auto default_path = root / "bulk_extractor.log";
    initialize(root, std::nullopt, level::info);
    write(level::warning, "test", "default diagnostic record");
    shutdown();
    REQUIRE(std::filesystem::exists(default_path));
    const auto default_lines = getLines(default_path);
    REQUIRE(requireFeature(default_lines, "default diagnostic record"));

    const auto explicit_path = root / "diagnostics.txt";
    initialize(root, explicit_path, level::debug);
    write(level::debug, "test", "explicit diagnostic record");
    shutdown();
    REQUIRE(std::filesystem::exists(explicit_path));
    const auto explicit_lines = getLines(explicit_path);
    REQUIRE(requireFeature(explicit_lines, "[test] explicit diagnostic record"));

    const auto non_directory = root / "not-a-directory";
    std::ofstream(non_directory) << "file";
    REQUIRE_THROWS_AS(initialize(root, non_directory / "diagnostics.log", level::info),
                      std::runtime_error);
}

TEST_CASE("diagnostic command-line configuration", "[logging]")
{
    const auto root = NamedTemporaryDirectory();
    const auto input = root / "input.raw";
    const auto outdir = root / "output";
    const auto log_path = root / "explicit.log";
    std::ofstream(input) << "logging@example.com\n";

    const std::string input_string = input.string();
    const std::string outdir_string = outdir.string();
    const std::string log_path_string = log_path.string();
    const char *argv[] = {
        "bulk_extractor", "-0q", "-J", "-x", "all", "-e", "email",
        "-d", "--log-file", log_path_string.c_str(),
        "-o", outdir_string.c_str(), input_string.c_str(), nullptr
    };
    std::stringstream output;
    REQUIRE(run_be(output, argv) == 0);
    REQUIRE(std::filesystem::exists(log_path));
    REQUIRE(requireFeature(getLines(log_path), "diagnostic logging initialized"));
    REQUIRE(requireFeature(getLines(log_path), "diagnostic level is debug"));
}

static std::string shell_quote(std::string_view value)
{
    std::string quoted{"'"};
    for (const char c : value) {
        if (c == '\'') {
            quoted += "'\\''";
        } else {
            quoted += c;
        }
    }
    return quoted + "'";
}

TEST_CASE("report DFXML validates against the bundled schema", "[end-to-end]")
{
    if (std::system("command -v xmllint >/dev/null 2>&1") != 0) {
        return;
    }

    const auto root = NamedTemporaryDirectory();
    const auto input = root / "input.raw";
    const auto outdir = root / "output";
    std::ofstream(input) << "schema@example.com\n";

    const std::string input_string = input.string();
    const std::string outdir_string = outdir.string();
    const char *argv[] = {
        "bulk_extractor", "-0q", "-x", "all", "-e", "email",
        "-o", outdir_string.c_str(), input_string.c_str(), nullptr
    };
    std::stringstream output;
    REQUIRE(run_be(output, argv) == 0);

    const auto schema = std::filesystem::path(TEST_TOP_SRCDIR) / "dfxml_schema" / "dfxml.xsd";
    const auto report = outdir / "report.xml";
    const auto command = "xmllint --noout --schema " + shell_quote(schema.string()) + " "
        + shell_quote(report.string());
    REQUIRE(std::system(command.c_str()) == 0);
}

TEST_CASE("dedupe mode defaults to legacy behavior and reports duplicate paths", "[end-to-end]")
{
    const auto root = NamedTemporaryDirectory();
    const auto input = root / "duplicate-gzip.raw";
    const auto gzip_path = test_dir() / "test_hello.gz";
    std::ifstream gzip_file(gzip_path, std::ios::binary);
    const std::string gzip((std::istreambuf_iterator<char>(gzip_file)),
                           std::istreambuf_iterator<char>());
    std::ofstream input_file(input, std::ios::binary);
    input_file.write(gzip.data(), gzip.size());
    input_file.write(gzip.data(), gzip.size());
    input_file.close();

    const auto run = [&](const std::filesystem::path &outdir, const char **argv) {
        std::stringstream output;
        REQUIRE(run_be(output, argv) == 0);
    };
    const std::string input_string = input.string();
    const auto mode0_outdir = root / "mode-0";
    const auto default_outdir = root / "default";
    const auto mode2_outdir = root / "mode-2";
    const std::string mode0_outdir_string = mode0_outdir.string();
    const std::string default_outdir_string = default_outdir.string();
    const std::string mode2_outdir_string = mode2_outdir.string();
    const char *mode0_argv[] = {
        "bulk_extractor", "-0q", "-J", "--dedupe-mode", "0", "-x", "all",
        "-e", "email", "-e", "gzip", "-o", mode0_outdir_string.c_str(),
        input_string.c_str(), nullptr
    };
    const char *default_argv[] = {
        "bulk_extractor", "-0q", "-J", "-x", "all", "-e", "email", "-e", "gzip",
        "-o", default_outdir_string.c_str(), input_string.c_str(), nullptr
    };
    const char *mode2_argv[] = {
        "bulk_extractor", "-0q", "-J", "--dedupe-mode", "2", "-x", "all",
        "-e", "email", "-e", "gzip", "-o", mode2_outdir_string.c_str(),
        input_string.c_str(), nullptr
    };
    run(mode0_outdir, mode0_argv);
    run(default_outdir, default_argv);
    run(mode2_outdir, mode2_argv);

    const auto email_count = [](const std::filesystem::path &outdir) {
        const auto lines = getLines(outdir / "email.txt");
        return std::count_if(lines.begin(), lines.end(), [](const auto &line) {
            return line.find("\thello@world.com\t") != std::string::npos;
        });
    };
    REQUIRE(email_count(mode0_outdir) == 2);
    REQUIRE(email_count(default_outdir) == 1);
    REQUIRE(email_count(mode2_outdir) == 1);
    REQUIRE(getLines(default_outdir / "email.txt") == getLines(mode2_outdir / "email.txt"));

    const sbuf_t decoded("hello@world.com\n");
    const std::string duplicate = "0-GZIP-0\t" + std::to_string(gzip.size())
        + "-GZIP-0\t" + decoded.hash();
    for (const auto &outdir : {mode0_outdir, default_outdir, mode2_outdir}) {
        const auto lines = getLines(outdir / "duplicates.txt");
        REQUIRE(std::find(lines.begin(), lines.end(), duplicate) != lines.end());
    }
}

TEST_CASE("Windows raw-device paths are recognized narrowly", "[image_process]")
{
    REQUIRE(process_raw::is_windows_raw_device_path(R"(\\.\PhysicalDrive0)"));
    REQUIRE(process_raw::is_windows_raw_device_path(R"(\\.\physicaldrive12)"));
    REQUIRE(process_raw::is_windows_raw_device_path("C:"));
    REQUIRE(process_raw::is_windows_raw_device_path(R"(\\.\C:)"));
    REQUIRE(process_raw::is_windows_raw_device_path(R"(\\?\Volume{01234567-89ab-cdef-0123-456789abcdef})"));

    REQUIRE_FALSE(process_raw::is_windows_raw_device_path(R"(\\.\PhysicalDrive)"));
    REQUIRE_FALSE(process_raw::is_windows_raw_device_path(R"(\\.\PhysicalDrive0\partition1)"));
    REQUIRE_FALSE(process_raw::is_windows_raw_device_path(R"(\\.\C:\)"));
    REQUIRE_FALSE(process_raw::is_windows_raw_device_path(R"(\\.\COM1)"));
    REQUIRE_FALSE(process_raw::is_windows_raw_device_path(R"(\\?\Volume{)"));
    REQUIRE_FALSE(process_raw::is_windows_raw_device_path(R"(\\?\Volume{not-a-guid})"));
    REQUIRE_FALSE(process_raw::is_windows_raw_device_path("disk.raw"));
}

TEST_CASE("e2e-email accepts current TLDs", "[end-to-end]")
{
    const auto root = NamedTemporaryDirectory();
    const auto input = root / "input.raw";
    const auto outdir = root / "output";
    std::ofstream(input) << "modern@wordcount.solutions punycode@example.xn--p1ai "
                            "bare.wordcount.solutions\n";

    const std::string input_string = input.string();
    const std::string outdir_string = outdir.string();
    const char *argv[] = {
        "bulk_extractor", "-0q", "-x", "all", "-e", "email",
        "-o", outdir_string.c_str(), input_string.c_str(), nullptr
    };
    std::stringstream output;
    REQUIRE(run_be(output, argv) == 0);

    const auto email = getLines(outdir / "email.txt");
    REQUIRE(requireFeature(email, "modern@wordcount.solutions"));
    REQUIRE(requireFeature(email, "punycode@example.xn--p1ai"));
    REQUIRE_FALSE(requireFeature(email, "bare.wordcount.solutions"));
}

TEST_CASE("e2e-stop-list", "[end-to-end]")
{
    const std::string bitlocker_key =
        "016357-554983-017490-229515-355432-139370-173008-116281";
    const auto root = NamedTemporaryDirectory();
    const auto input = root / "input.raw";
    const auto stop_list = root / "stop-list.txt";
    const auto outdir = root / "output";
    std::ofstream(input) << "keep@example.com stop@example.com\n"
                         << bitlocker_key << "\n";
    std::ofstream(stop_list) << "stop@example.com\n" << bitlocker_key << "\n";

    const std::string input_string = input.string();
    const std::string stop_list_string = stop_list.string();
    const std::string outdir_string = outdir.string();
    const char *argv[] = {
        "bulk_extractor", "-0q", "-x", "all", "-e", "email", "-e", "accts",
        "-w", stop_list_string.c_str(),
        "-o", outdir_string.c_str(), input_string.c_str(), nullptr
    };
    std::stringstream output;
    REQUIRE(run_be(output, argv) == 0);

    const auto email = getLines(outdir / "email.txt");
    REQUIRE(requireFeature(email, "keep@example.com"));
    REQUIRE(std::none_of(email.begin(), email.end(), [](const auto &line) {
        return line.find("stop@example.com") != std::string::npos;
    }));
    const auto stopped = getLines(outdir / "email_stopped.txt");
    REQUIRE(requireFeature(stopped, "stop@example.com"));
    const auto alerts = getLines(outdir / "alerts.txt");
    REQUIRE(requireFeature(alerts, bitlocker_key));

    std::filesystem::remove_all(root);
}

TEST_CASE("e2e-context-sensitive-stop-list", "[end-to-end]")
{
    const auto root = NamedTemporaryDirectory();
    const auto input = root / "input.raw";
    const auto baseline_outdir = root / "baseline";
    const auto stop_list = root / "stop-list.txt";
    const auto outdir = root / "output";
    std::ofstream(input) << "alpha before same@example.com alpha after\n"
                         << std::string(256, 'x') << "\n"
                         << "beta before same@example.com beta after\n";

    const std::string input_string = input.string();
    const std::string baseline_outdir_string = baseline_outdir.string();
    const char *baseline_argv[] = {
        "bulk_extractor", "-0q", "-x", "all", "-e", "email",
        "-o", baseline_outdir_string.c_str(), input_string.c_str(), nullptr
    };
    std::stringstream output;
    REQUIRE(run_be(output, baseline_argv) == 0);
    const auto baseline = getLines(baseline_outdir / "email.txt");
    const auto alpha = std::find_if(baseline.begin(), baseline.end(), [](const auto &line) {
        return line.find("same@example.com") != std::string::npos
            && line.find("alpha before") != std::string::npos;
    });
    REQUIRE(alpha != baseline.end());
    REQUIRE(std::count_if(baseline.begin(), baseline.end(), [](const auto &line) {
        return line.find("same@example.com") != std::string::npos;
    }) == 2);
    std::ofstream(stop_list) << *alpha << "\n";

    const std::string stop_list_string = stop_list.string();
    const std::string outdir_string = outdir.string();
    const char *argv[] = {
        "bulk_extractor", "-0q", "-x", "all", "-e", "email",
        "-w", stop_list_string.c_str(),
        "-o", outdir_string.c_str(), input_string.c_str(), nullptr
    };
    REQUIRE(run_be(output, argv) == 0);

    const auto email = getLines(outdir / "email.txt");
    const auto stopped = getLines(outdir / "email_stopped.txt");
    REQUIRE(std::count_if(email.begin(), email.end(), [](const auto &line) {
        return line.find("same@example.com") != std::string::npos;
    }) == 1);
    REQUIRE(requireFeature(email, "beta before"));
    REQUIRE(std::count_if(stopped.begin(), stopped.end(), [](const auto &line) {
        return line.find("same@example.com") != std::string::npos;
    }) == 1);
    REQUIRE(requireFeature(stopped, "alpha before"));

    std::filesystem::remove_all(root);
}

TEST_CASE("e2e-alert-list", "[end-to-end]")
{
    const auto root = NamedTemporaryDirectory();
    const auto input = root / "input.raw";
    const auto alert_list = root / "alert-list.txt";
    const auto outdir = root / "output";
    std::ofstream(input) << "ordinary@example.com C:\\temp alert@example.com\n";
    std::ofstream(alert_list) << "alert@example.com\n";

    const std::string input_string = input.string();
    const std::string alert_list_string = alert_list.string();
    const std::string outdir_string = outdir.string();
    const char *argv[] = {
        "bulk_extractor", "-0q", "-Eemail", "-r", alert_list_string.c_str(),
        "-o", outdir_string.c_str(), input_string.c_str(), nullptr
    };
    std::stringstream output;
    REQUIRE(run_be(output, argv) == 0);

    const auto email = getLines(outdir / "email.txt");
    REQUIRE(requireFeature(email, "ordinary@example.com"));
    REQUIRE(requireFeature(email, "alert@example.com"));
    const auto alerts = getLines(outdir / "ALERTS_found.txt");
    REQUIRE(requireFeature(alerts, "alert@example.com"));
    const auto email_match = std::find_if(email.begin(), email.end(), [](const auto &line) {
        return line.find("alert@example.com") != std::string::npos;
    });
    const auto alert_match = std::find_if(alerts.begin(), alerts.end(), [](const auto &line) {
        return line.find("alert@example.com") != std::string::npos;
    });
    REQUIRE(email_match != email.end());
    REQUIRE(alert_match != alerts.end());
    REQUIRE(*alert_match == *email_match);

    std::filesystem::remove_all(root);
}

#ifndef _WIN32
class scoped_environment {
    std::string name;
    std::optional<std::string> previous_value;
public:
    scoped_environment(const char *name_, const char *value) : name(name_), previous_value()
    {
        if (const char *previous = getenv(name.c_str())) {
            previous_value = previous;
        }
        setenv(name.c_str(), value, 1);
    }
    ~scoped_environment()
    {
        if (previous_value) {
            setenv(name.c_str(), previous_value->c_str(), 1);
        } else {
            unsetenv(name.c_str());
        }
    }
};

TEST_CASE("restart crash hook count", "[end-to-end]")
{
    feature_recorder_set::flags_t flags;
    scanner_config sc;
    {
        scoped_environment outer("BE_TEST_CRASH_AFTER_WORK_START", "2");
        {
            scoped_environment inner("BE_TEST_CRASH_AFTER_WORK_START", "1");
            REQUIRE(std::string(getenv("BE_TEST_CRASH_AFTER_WORK_START")) == "1");
        }
        REQUIRE(std::string(getenv("BE_TEST_CRASH_AFTER_WORK_START")) == "2");
    }
    {
        scoped_environment hook("BE_TEST_CRASH_AFTER_WORK_START", "2");
        scanner_set ss(sc, flags, nullptr);
        REQUIRE_FALSE(ss.should_test_crash_after_work_start());
        REQUIRE(ss.should_test_crash_after_work_start());
        REQUIRE_FALSE(ss.should_test_crash_after_work_start());
    }
    {
        scoped_environment hook("BE_TEST_CRASH_AFTER_WORK_START", "0");
        REQUIRE_THROWS_AS(scanner_set(sc, flags, nullptr), std::invalid_argument);
    }
    {
        scoped_environment hook("BE_TEST_CRASH_AFTER_WORK_START", "1");
        scanner_set ss(sc, flags, nullptr);
        REQUIRE(ss.should_test_crash_after_work_start());
    }
    for (const char *value : {"invalid", "1x"}) {
        scoped_environment hook("BE_TEST_CRASH_AFTER_WORK_START", value);
        REQUIRE_THROWS_AS(scanner_set(sc, flags, nullptr), std::invalid_argument);
    }
}

TEST_CASE("e2e-restart-after-controlled-crash", "[end-to-end]")
{
    const auto root = NamedTemporaryDirectory();
    const auto input = root / "input.raw";
    const auto outdir = root / "output";
    std::ofstream(input) << "before@example.com\n" << std::string(16384, 'x')
                         << "\nafter@example.com\n";

    const std::string input_string = input.string();
    const std::string outdir_string = outdir.string();
    const char *argv[] = {"bulk_extractor", "-0q", "-J", "-G", "4096", "-Eemail",
                          "-o", outdir_string.c_str(), input_string.c_str(), nullptr};

    const pid_t child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        setenv("BE_TEST_CRASH_AFTER_WORK_START", "1", 1);
        std::stringstream output;
        run_be(output, argv);
        std::_Exit(99);
    }

    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 86);

    const auto report = outdir / "report.xml";
    REQUIRE(std::filesystem::exists(report));
    grep("debug:work_start", report);
    REQUIRE_FALSE(requireFeature(getLines(report), "debug:work_stop"));

    std::stringstream output;
    REQUIRE(run_be(output, argv) == 0);
    grep("debug:work_start", report);
    grep("debug:work_stop", report);
    REQUIRE_FALSE(requireFeature(getLines(outdir / "email.txt"), "before@example.com"));
    REQUIRE(requireFeature(getLines(outdir / "email.txt"), "after@example.com"));

    const std::string old_report_prefix = "report.xml.";
    REQUIRE(std::any_of(std::filesystem::directory_iterator(outdir),
                        std::filesystem::directory_iterator(), [&](const auto &entry) {
                            return entry.path().filename().string().rfind(old_report_prefix, 0) == 0;
                        }));
    std::filesystem::remove_all(root);
}
#endif

TEST_CASE("e2e-zap-removes-nested-output", "[end-to-end]")
{
    const auto root = NamedTemporaryDirectory();
    const auto input = root / "input.raw";
    const auto outdir = root / "output";
    const auto nested = outdir / "nested" / "deeper";
    std::ofstream(input) << "input\n";
    std::filesystem::create_directories(nested);
    std::ofstream(outdir / "stale.txt") << "stale\n";
    std::ofstream(nested / "stale.txt") << "stale\n";

    const std::string input_string = input.string();
    const std::string outdir_string = outdir.string();
    const char *argv[] = {
        "bulk_extractor", "-0q", "-x", "all", "-Z", "-o", outdir_string.c_str(),
        input_string.c_str(), nullptr
    };
    std::stringstream output;
    REQUIRE(run_be(output, argv) == 0);
    REQUIRE(std::filesystem::is_directory(outdir));
    REQUIRE_FALSE(std::filesystem::exists(outdir / "stale.txt"));
    REQUIRE_FALSE(std::filesystem::exists(nested));
    REQUIRE(std::filesystem::exists(outdir / "report.xml"));

    std::filesystem::remove_all(root);
}

#if defined(HAVE_SYS_RESOURCE_H) && defined(HAVE_SIGNAL_H)
class file_size_limit {
    struct rlimit old_limit {};
    struct sigaction old_action {};
public:
    file_size_limit()
    {
        if (getrlimit(RLIMIT_FSIZE, &old_limit) != 0) {
            throw std::runtime_error("getrlimit(RLIMIT_FSIZE) failed");
        }
        struct sigaction action {};
        action.sa_handler = SIG_IGN;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGXFSZ, &action, &old_action) != 0) {
            throw std::runtime_error("sigaction(SIGXFSZ) failed");
        }

        struct rlimit limit = old_limit;
        limit.rlim_cur = 0;
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0) {
            sigaction(SIGXFSZ, &old_action, nullptr);
            throw std::runtime_error("setrlimit(RLIMIT_FSIZE) failed");
        }
    }

    ~file_size_limit()
    {
        setrlimit(RLIMIT_FSIZE, &old_limit);
        sigaction(SIGXFSZ, &old_action, nullptr);
    }
};
#endif

/****************************************************************
 * Test process_dir
 */
TEST_CASE("process_dir", "[process_dir]") {

    /* This should throw NoSuchFile because there is is an E01 file */
    REQUIRE_THROWS_AS(image_process::open( test_dir(), true, 65536, 65536), image_process::FoundDiskImage);

    /* Get the right return code */
    std::filesystem::path inpath = test_dir();
    std::string inpath_string = inpath.string();
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string outdir_string = outdir.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor", notify(), "-Ro", outdir_string.c_str(), inpath_string.c_str(), nullptr};
    int ret = run_be(ss, ss, argv);
    REQUIRE( ret==6 );

    /* This should return the jpegs */
    std::unique_ptr<image_process> p;
    try {
        p = image_process::open( test_dir() / "jpegs", true, 65536, 65536);
    }
    catch (image_process::FoundDiskImage &e) {
        std::cerr << "FoundDiskImage: " << e.what() << std::endl;
        exit(1);
    }
    catch (image_process::IsADirectory &e) {
        std::cerr << "IsAdirectory: " << e.what() << std::endl;
        exit(1);
    }
    catch (image_process::NoSuchFile &e) {
        std::cerr << "NoSuchFile: " << e.what() << std::endl;
        std::cerr << "Current Directory: " << std::filesystem::current_path() << std::endl;
        exit(1);
    }

    //int count = 0;
    for( image_process::iterator it = p->begin(); it != p->end(); ++it ){
        //count++;
        pos0_t pos0 = it.get_pos0();
        REQUIRE( pos0.str().find(".jpg") != std::string::npos );
    }
}


TEST_CASE("e2e-no-args", "[end-to-end]") {
    const char *argv[] = {"bulk_extractor", nullptr};
    std::stringstream ss;
    int ret = run_be(ss, argv);
    REQUIRE( ret==3 );                  // produces 3
}

/* Test -h */
TEST_CASE("e2e-h", "[end-to-end]") {
    /* Try the -h option */
    const char *argv[] = {"bulk_extractor", "-h", nullptr};
    std::stringstream ss;
    int ret = run_be(ss, argv);
    REQUIRE( ret==1 );                  // -h now produces 1
}

/* Test -H */
TEST_CASE("e2e-H", "[end-to-end]") {
    /* Try the -H option */
    const char *argv[] = {"bulk_extractor", "-H", nullptr};
    std::stringstream ss;
    int ret = run_be(ss, argv);
    REQUIRE( ret==2 );                  // -H produces 2
}

TEST_CASE("retired numeric debug options report help", "[end-to-end]")
{
    const char *short_mask[] = {"bulk_extractor", "-d8", nullptr};
    const char *long_mask[] = {"bulk_extractor", "--debug=1", nullptr};
    const char *debug_help[] = {"bulk_extractor", "-D", nullptr};

    for (const auto argv : {short_mask, long_mask, debug_help}) {
        std::stringstream cout, cerr;
        REQUIRE(run_be(cout, cerr, argv) == 1);
        REQUIRE(cerr.str().find("have been retired") != std::string::npos);
        REQUIRE(cerr.str().find("Usage:") != std::string::npos);
    }

    const char *invalid[] = {"bulk_extractor", "--not-a-real-option", nullptr};
    std::stringstream cout, cerr;
    REQUIRE(run_be(cout, cerr, invalid) == 1);
    REQUIRE(cerr.str().find("error:") != std::string::npos);
    REQUIRE(cerr.str().find("Usage:") != std::string::npos);
}

/* Run on the first 100k of the emails dataset
 * bulk_extractor -0q -o [outdir] nps-2010-emails.100k.raw
 * Runs twice, so that we can also test the restarting logic
 */
TEST_CASE("e2e-0", "[end-to-end]") {
    std::filesystem::path inpath = test_dir() / "nps-2010-emails.100k.raw";
    std::filesystem::path outdir = NamedTemporaryDirectory() / "output with spaces";

    /* Try to run twice. There seems to be a problem with the second time through.  */
    std::string inpath_string = inpath.string();
    std::string outdir_string = outdir.string();
    std::stringstream cout, cerr;
    const char *argv[] = {"bulk_extractor", "-0q", "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};
    int ret = run_be(cout, cerr, argv);
    if (ret!=0) {
        std::cerr << "STDOUT:" << std::endl << cout.str() << std::endl << std::endl << "STDERR:" << std::endl << cerr.str() << std::endl;
        REQUIRE( ret==0 );
    }

    /* make sure that there are both debug:work_start and debug:work_stop tags in the output */
    auto xml_file = outdir_string + "/report.xml";
    grep( "debug:work_start", xml_file);
    grep( "debug:work_stop", xml_file);

    if (system("command -v xmllint >/dev/null 2>&1") == 0) {
        std::string validate = std::string("xmllint --noout ") + shell_quote(xml_file);
        REQUIRE(system(validate.c_str()) == 0);
    }

    // This is the second time through - clear cout and cerr first
    // https://stackoverflow.com/questions/20731/how-do-you-clear-a-stringstream-variable
    std::stringstream().swap(cout);
    std::stringstream().swap(cerr);

    // Re-run to make sure that works
    ret = run_be(cout, cerr, argv);
    if (ret!=0) {
        std::cerr << "STDOUT:" << std::endl << cout.str() << std::endl << std::endl
                  << "STDERR:" << std::endl << cerr.str() << std::endl;
        REQUIRE( ret==0 );
    }

    /* make sure that both tags ended up in the second XML file (the one created from restarting) */
    grep( "debug:work_start", xml_file);
    grep( "debug:work_stop", xml_file);
}

TEST_CASE("e2e banner file", "[end-to-end]") {
    const std::filesystem::path inpath = test_dir() / "nps-2010-emails.100k.raw";
    const std::filesystem::path outdir = NamedTemporaryDirectory();
    const std::filesystem::path banner = outdir / "banner.txt";
    std::ofstream(banner) << "test banner\nsecond line\n";
    const std::string inpath_string = inpath.string();
    const std::string outdir_string = outdir.string();
    const std::string banner_string = banner.string();
    std::stringstream cout, cerr;
    const char *argv[] = {"bulk_extractor", "-0q", "-b", banner_string.c_str(), "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};

    REQUIRE(run_be(cout, cerr, argv) == 0);
    grep("# test banner", outdir / "email.txt");
    grep("# second line", outdir / "email.txt");
}

TEST_CASE("e2e-disk-write-error-stops-notifier", "[end-to-end]") {
#if defined(HAVE_SYS_RESOURCE_H) && defined(HAVE_SIGNAL_H)
    std::filesystem::path inpath = test_dir() / "nps-2010-emails.100k.raw";
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string inpath_string = inpath.string();
    std::string outdir_string = outdir.string();
    std::stringstream cout, cerr;

    {
        file_size_limit disk_full;
        const char *argv[] = {"bulk_extractor", "--notify_async", "-0q", "-x", "all", "-e", "email",
                              "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};
        REQUIRE(run_be(cout, cerr, argv) == 6);
    }
    REQUIRE(cerr.str().find("Disk write error during Phase 1") != std::string::npos);
#else
    SUCCEED("This platform has no file-size resource limit.");
#endif
}

/*
 * -x all -e wordlist
 */
TEST_CASE("select_scanners", "[end-to-end]") {
    std::filesystem::path inpath = test_dir() / "pdf_words2.pdf";
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string inpath_string = inpath.string();
    std::string outdir_string = outdir.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor", "-0q", "-x", "all", "-e", "wordlist", "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};
    int ret = run_be(ss, std::cerr, argv);
    REQUIRE( ret==0 );

    auto lines = getLines( outdir / "report.xml" );
    auto startpos = std::find(lines.begin(), lines.end(), "    <scanners>");
    auto endpos = std::find(lines.begin(), lines.end(), "    </scanners>");
    REQUIRE( startpos != lines.end());
    REQUIRE( endpos != startpos + 1);
}

TEST_CASE("enable_all_scanners", "[end-to-end]") {
    const std::filesystem::path inpath = test_dir() / "pdf_words2.pdf";
    const std::filesystem::path outdir = NamedTemporaryDirectory();
    const std::string inpath_string = inpath.string();
    const std::string outdir_string = outdir.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor", "-0q", "-x", "all", "-e", "all",
                          "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};
    REQUIRE(run_be(ss, std::cerr, argv) == 0);

    const auto lines = getLines(outdir / "report.xml");
    const auto startpos = std::find(lines.begin(), lines.end(), "    <scanners>");
    const auto endpos = std::find(lines.begin(), lines.end(), "    </scanners>");
    REQUIRE(startpos != lines.end());
    REQUIRE(endpos != lines.end());
    REQUIRE(std::count(startpos, endpos, "      <scanner>email</scanner>") == 1);
    REQUIRE(std::count(startpos, endpos, "      <scanner>accts</scanner>") == 1);
    REQUIRE(std::count_if(startpos, endpos, [](const std::string& line) {
        return line.find("<scanner>") != std::string::npos;
    }) > 10);
}

TEST_CASE("select_disabled_scanner", "[end-to-end]") {
    std::filesystem::path inpath = test_dir() / "pdf_words2.pdf";
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string inpath_string = inpath.string();
    std::string outdir_string = outdir.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor", "-0q", "-x", "all", "-e", "outlook", "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};
    REQUIRE( run_be(ss, std::cerr, argv) == 0 );

    auto lines = getLines( outdir / "report.xml" );
    auto startpos = std::find(lines.begin(), lines.end(), "    <scanners>");
    auto endpos = std::find(lines.begin(), lines.end(), "    </scanners>");
    REQUIRE( startpos != lines.end() );
    REQUIRE( endpos != lines.end() );
    REQUIRE( std::count(startpos, endpos, "      <scanner>outlook</scanner>") == 1 );
    REQUIRE( std::count_if(startpos, endpos, [](const std::string& line) { return line.find("<scanner>") != std::string::npos; }) == 1 );
}

TEST_CASE("load_scanner_plugin", "[end-to-end]") {
    std::filesystem::path inpath = test_dir() / "pdf_words2.pdf";
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string inpath_string = inpath.string();
    std::string outdir_string = outdir.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor", "-0q", "-x", "all", "-P", TEST_PLUGIN_DIR, "-e", "test_plugin", "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};
    REQUIRE(run_be(ss, std::cerr, argv) == 0);

    auto lines = getLines(outdir / "report.xml");
    REQUIRE(std::count(lines.begin(), lines.end(), "      <scanner>test_plugin</scanner>") == 1);
}

TEST_CASE("missing plugin is rejected", "[end-to-end]") {
    scanner_config sc;
    sc.outdir = NamedTemporaryDirectory();
    feature_recorder_set::flags_t flags;
    scanner_set ss(sc, flags, nullptr);

    try {
        ss.add_scanner_file((sc.outdir / "missing_plugin").string());
        FAIL("missing plugin was accepted");
    } catch (const std::runtime_error& e) {
        REQUIRE(std::string(e.what()).find("cannot load scanner plugin") != std::string::npos);
    }
}

/* -f simsong
 */
TEST_CASE("scan_find", "[end-to-end]") {
    std::filesystem::path inpath = test_dir() / "pdf_words2.pdf";
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string inpath_string = inpath.string();
    std::string outdir_string = outdir.string();
    std::stringstream cout, cerr;
    const char *argv[] = {"bulk_extractor", "-0q", "-f", "simsong", "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};
    int ret = run_be(cout, cerr, argv);
    if (ret!=0) {
        std::cerr << "STDOUT:" << std::endl << cout.str() << std::endl << std::endl << "STDERR:" << std::endl << cerr.str() << std::endl;
        REQUIRE( ret==0 );
    }

    /* Look for "simsong" in output */
    std::cerr << "outdir: " << outdir << std::endl;
    grep( Feature(pos0_t("70-PDF-366"), "simsong", ""), outdir / "find.txt" );
}

TEST_CASE("scan_find case-sensitive option", "[end-to-end]") {
    const auto root = NamedTemporaryDirectory();
    const auto input = root / "input.raw";
    std::ofstream(input) << "CaseSensitive\n" << std::string(65536, 'x');
    const std::string input_string = input.string();

    const auto default_outdir = root / "default";
    const std::string default_outdir_string = default_outdir.string();
    const char *default_argv[] = {"bulk_extractor", "-0q", "-f", "casesensitive",
                                  "-o", default_outdir_string.c_str(), input_string.c_str(), nullptr};
    std::stringstream output;
    REQUIRE(run_be(output, default_argv) == 0);
    REQUIRE(requireFeature(getLines(default_outdir / "find.txt"), "CaseSensitive"));

    const auto sensitive_outdir = root / "sensitive";
    const std::string sensitive_outdir_string = sensitive_outdir.string();
    const char *sensitive_argv[] = {"bulk_extractor", "-0q", "--find-case-sensitive", "-f", "casesensitive",
                                    "-o", sensitive_outdir_string.c_str(), input_string.c_str(), nullptr};
    REQUIRE(run_be(output, sensitive_argv) == 0);
    REQUIRE_FALSE(requireFeature(getLines(sensitive_outdir / "find.txt"), "CaseSensitive"));
}

/*
 * Test the 5gb flat file if it is present and if the DEBUG_5G environment variable is set.
 */

TEST_CASE("5gb-flatfile", "[end-to-end]") {
    /* Make a 5GB file and try to read it. Make sure we get back the known content. */
    if (!getenv_debug("DEBUG_5G")){
        std::cerr << "DEBUG_5G not set; skipping 5gb-flatfile test" << std::endl;
        return;
    }
    std::cerr << "DEBUG_5G is set; starting 5G test" << std::endl;

    const uint64_t count = 5000;
    const uint64_t sz    = 1000000;
    std::filesystem::path fgb_path     = std::filesystem::temp_directory_path() / "5gb-flatfile.raw";
    std::filesystem::path fgb_path_tmp = std::filesystem::temp_directory_path() / "5gb-flatfile.raw.tmp";

    if (!std::filesystem::exists( fgb_path )) {
        std::cout << "Creating 5GB flatfile " << fgb_path << " to test >4GiB file handling" << std::endl;
	// This takes a while, so we write to a tmp file in case we are interrupted.
        std::ofstream of(fgb_path_tmp, std::ios::out | std::ios::binary);
        if (! of.is_open()) {
            std::cerr << "Cannot open " << std::filesystem::absolute(fgb_path) << " for writing: " << ::strerror(errno) << std::endl;
        }
        REQUIRE( of.is_open() );
        char *spaces = new char[sz];
        memset(spaces,' ',sz);
        for (unsigned int i=0;i<count;i++){
            of.write(spaces,sz);
            if (of.rdstate() & (std::ios::badbit|std::ios::failbit|std::ios::eofbit)){
                std::cerr << "write failed: " << ::strerror(errno) << std::endl;
            }
            REQUIRE( (of.rdstate() & (std::ios::badbit|std::ios::failbit|std::ios::eofbit)) == 0 );
        }
        of << "email_one@company.com "; // 22 characters
        of << "email_two@company.com "; // 22 characters
        of.close();
	std::filesystem::rename( fgb_path_tmp, fgb_path );
    }
    REQUIRE( std::filesystem::file_size( fgb_path ) == count * sz + 22 * 2);
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string outdir_string = outdir.string();
    std::string fgb_string = fgb_path.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor","-Eemail", notify(), "-1q", "-o", outdir_string.c_str(), fgb_string.c_str(), nullptr};
    int ret = run_be(ss, std::cerr, argv);
    REQUIRE( ret==0 );
    /* Look for the output line */
    auto lines = getLines( outdir / "report.xml" );
    auto pos = std::find(lines.begin(), lines.end(), "    <hashdigest type='SHA1'>dd3aa4543413c448433e2e504424a32c886abdb4</hashdigest>");
    REQUIRE( pos != lines.end());
}

TEST_CASE("30mb-segmented", "[end-to-end]") {
    if (getenv_debug("DEBUG_FAST")){
        std::cerr << "DEBUG_FAST set; 30mb-segmented test" << std::endl;
        return;
    }

    /* make a segmented file, but this time with 20MB segments */
    const uint64_t count = 1000 * 1000;
    const int segments = 5;
    std::filesystem::path seg_base;
    for (int segment = 0; segment < segments; segment++) {
        char fname[64];
        snprintf(fname,sizeof(fname),"30mb-segmented.00%d", segment);
        std::filesystem::path seg_path = std::filesystem::temp_directory_path() / fname;
        if (segment==0) seg_base = seg_path;
        if (!std::filesystem::exists( seg_path ) ||
            std::filesystem::file_size( seg_path ) < 30000000) {
            std::ofstream of(seg_path, std::ios::out | std::ios::binary);
            REQUIRE( of.is_open());
            for (unsigned int i=0;i<count;i++){
                of << "This is segment " << segment << " line " << i << " \n";
            }
            if (segment == segments-1) {
                of << "email_one@company.com "; // 22 characters
                of << "email_two@company.com "; // 22 characters
            }
            of.close();
        }
    }
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string outdir_string = outdir.string();
    std::string seg_string = seg_base.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor","-Eemail", notify(), "-1q", "-o", outdir_string.c_str(), seg_string.c_str(), nullptr};
    int ret = run_be(ss, std::cerr, argv);
    REQUIRE( ret==0 );

    auto lines = getLines( outdir / "report.xml" );
    auto pos = std::find(lines.begin(), lines.end(),
                         "    <hashdigest type='SHA1'>d8a220406f4261335a78df2bd3778568677a6c36</hashdigest>");
    REQUIRE( pos != lines.end());
}

TEST_CASE("path-printer2", "[end-to-end]") {
    std::filesystem::path inpath = test_dir() / "test_base64json.txt";
    std::string inpath_string = inpath.string();
    const char *argv[] = {"bulk_extractor", "-p","0:64/h", inpath_string.c_str(), nullptr};
    std::stringstream ss;
    int ret = run_be(ss, std::cerr, argv);
    std::string EXPECTED =
        "0000: 5733 7369 4d53 4936 4943 4a76 626d 5641 596d 467a 5a54 5930 4c6d 4e76 6253 4a39 W3siMSI6ICJvbmVAYmFzZTY0LmNvbSJ9\n"
        "0020: 4c43 4237 496a 4969 4f69 4169 6448 6476 5147 4a68 6332 5532 4e43 356a 6232 3069 LCB7IjIiOiAidHdvQGJhc2U2NC5jb20i\n";
    REQUIRE( ret == 0);
    REQUIRE( ss.str() == EXPECTED);
}

TEST_CASE("e2e-CFReDS001", "[end-to-end]") {
#ifndef HAVE_LIBEWF
    SUCCEED("libewf not available; skipping E01 end-to-end test");
    return;
#endif
    if (getenv_debug("DEBUG_FAST")){
        std::cerr << "DEBUG_FAST set; e2e-CFReDS001" << std::endl;
        return;
    }

    std::filesystem::path inpath = test_dir() / "CFReDS001.E01";
    std::string inpath_string = inpath.string();
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string outdir_string = outdir.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor",notify(), "-1qo",outdir_string.c_str(), inpath_string.c_str(), nullptr};
    int ret = run_be(ss, argv);
    REQUIRE( ret==0 );
}

// Public NPS corpus fixture: https://digitalcorpora.org/corpora/disk-images/nps-2010-emails/
TEST_CASE("e2e-nps-2010-email-word-pdfs", "[end-to-end]") {
#ifndef HAVE_LIBEWF
    SUCCEED("libewf not available; skipping E01 end-to-end test");
    return;
#endif
    const std::filesystem::path inpath = test_dir() / "nps-2010-emails.E01";
    const std::filesystem::path outdir = NamedTemporaryDirectory();
    const std::string inpath_string = inpath.string();
    const std::string outdir_string = outdir.string();
    std::stringstream output;
    const char *argv[] = {"bulk_extractor", "-0q", "-x", "all", "-e", "email", "-e", "pdf",
                          "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};

    REQUIRE(run_be(output, argv) == 0);
    const auto email = getLines(outdir / "email.txt");
    REQUIRE(requireFeature(email, "user_doc_pdf@microsoftword.com"));
    REQUIRE(requireFeature(email, "user_docx_pdf@microsoftword.com"));
}

TEST_CASE("e2e-jpeg", "[end-to-end]") {
    std::filesystem::path inpath = test_dir() / "len6192.jpg";
    std::string inpath_string = inpath.string();
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string outdir_string = outdir.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor",notify(), "-S","jpeg_carve_mode=2","-1q","-o",outdir_string.c_str(), inpath_string.c_str(), nullptr};
    int ret = run_be(ss, argv);
    REQUIRE( ret==0 );
    auto lines = getLines( outdir / "report.xml" );
    auto pos = std::find(lines.begin(), lines.end(),
                         "    <hashdigest type='SHA1'>69cee372e6cd7e8e3181aebdb03fc53e18124bff</hashdigest>");
    REQUIRE( pos != lines.end());
}

TEST_CASE("e2e-jpeg-carving-disabled", "[end-to-end]") {
    std::filesystem::path inpath = test_dir() / "len6192.jpg";
    std::string inpath_string = inpath.string();
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string outdir_string = outdir.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor", notify(), "-S", "jpeg_carve_mode=0", "-1q", "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};
    int ret = run_be(ss, argv);
    REQUIRE( ret == 0 );
    REQUIRE_FALSE( std::filesystem::exists(outdir / "jpeg_carved") );
}

TEST_CASE("e2e-jpeg-carving-respects-recorder-size-limits", "[end-to-end]") {
    const std::filesystem::path inpath = test_dir() / "len6192.jpg";
    const std::string inpath_string = inpath.string();

    for (const char* limit : {"jpeg_min_carve_size=7000", "jpeg_max_carve_size=6000"}) {
        const std::filesystem::path outdir = NamedTemporaryDirectory();
        const std::string outdir_string = outdir.string();
        std::stringstream output;
        const char* argv[] = {"bulk_extractor", notify(), "-S", "jpeg_carve_mode=2", "-S", limit,
                              "-1q", "-o", outdir_string.c_str(), inpath_string.c_str(), nullptr};
        REQUIRE(run_be(output, argv) == 0);
        REQUIRE_FALSE(std::filesystem::exists(outdir / "jpeg_carved"));
    }
}

/* Run bulk_extractor on an image, decmpfs_apfs.raw by default, and return email.txt. All five decoding
 * limits are set on every run, because a limit set with -S stays set for the later runs in this process.
 */
static std::vector<std::string> decmpfs_e2e_email(const std::vector<std::string> &options,
                                                 uint32_t decmpfs_max_uncompr_size = 256 * 1024 * 1024,
                                                 uint32_t lzfse_max_uncompr_size = 256 * 1024 * 1024,
                                                 const std::filesystem::path &image = test_dir() / "decmpfs_apfs.raw")
{
    const std::filesystem::path outdir = NamedTemporaryDirectory();
    std::vector<std::string> args {"bulk_extractor", notify(),
                                   "-S", "decmpfs_max_uncompr_size=" + std::to_string(decmpfs_max_uncompr_size),
                                   "-S", "lzfse_max_uncompr_size=" + std::to_string(lzfse_max_uncompr_size),
                                   "-S", "decmpfs_max_uncompr_total=1073741824",
                                   "-S", "lzfse_max_uncompr_total=1073741824",
                                   "-S", "gzip_max_uncompr_total=1073741824"};
    args.insert(args.end(), options.begin(), options.end());
    args.insert(args.end(), {"-1q", "-o", outdir.string(), image.string()});
    std::vector<const char *> argv;
    for (const auto &arg : args) {
        argv.push_back(arg.c_str());
    }
    argv.push_back(nullptr);
    std::stringstream output;
    REQUIRE(run_be(output, argv.data()) == 0);
    return getLines(outdir / "email.txt");
}

static long count_lines(const std::vector<std::string> &lines, const std::string &text)
{
    return std::count_if(lines.begin(), lines.end(), [&text](const auto &line) {
        return line.find(text) != std::string::npos;
    });
}

TEST_CASE("e2e-decmpfs", "[end-to-end]") {
    /* Without scan_decmpfs, scan_lzfse decodes the LZFSE streams of the compressed files too */
    auto email = decmpfs_e2e_email({"-x", "decmpfs"});
    REQUIRE(count_lines(email, "-DECMPFS-") == 0);
    REQUIRE(count_lines(email, "-LZFSE-") == 7);

    /* Both scanners are on by default, and each stream is decoded once */
    email = decmpfs_e2e_email({});
    REQUIRE(count_lines(email, "-DECMPFS-") == 12);
    REQUIRE(count_lines(email, "-LZFSE-") == 2);
    REQUIRE(requireFeature(email, "485734-LZFSE-1000\tin.the.slack@example.com"));
    REQUIRE(requireFeature(email, "573440-LZFSE-2500\traw.stream@example.com"));
}

TEST_CASE("e2e-decmpfs-max-uncompr-size", "[end-to-end]") {
    /* A fork is decoded up to the limit, and the chunk that reaches it whole. t08_lzvn.txt and t12_lzfse.txt
     * are 150000 bytes, and these limits are reached in their second chunks of 65536. */
    for (const uint32_t limit : {131072, 70000}) {
        const auto email = decmpfs_e2e_email({}, limit);
        REQUIRE(requireFeature(email, "393216-DECMPFS-65524\tchunk.boundary@example.com"));
        REQUIRE(requireFeature(email, "495616-DECMPFS-80000\ttype12.chunk1@example.com"));
        REQUIRE(count_lines(email, "-DECMPFS-140000\t") == 0);
        /* scan_lzfse decodes the LZFSE chunks past the limit on their own */
        REQUIRE(requireFeature(email, "499949-LZFSE-8928\ttype12.chunk2@example.com"));
        REQUIRE(count_lines(email, "type12.chunk") == 3);
    }

    /* Inline data must decode to the size in the attribute, so a file over the limit is skipped:
     * t07_lzvn.txt is 3000 bytes and t07_stored.txt 600. t12_lzfse.txt's first chunk is decoded. */
    auto email = decmpfs_e2e_email({}, 2999);
    REQUIRE(count_lines(email, "380928-DECMPFS-") == 0);
    REQUIRE(requireFeature(email, "389120-DECMPFS-200\ttype7.stored@example.com"));
    REQUIRE(requireFeature(email, "495616-DECMPFS-10000\ttype12.chunk0@example.com"));
    REQUIRE(count_lines(email, "type12.chunk") == 3);

    email = decmpfs_e2e_email({});      // and back to the default, for the tests after
    REQUIRE(count_lines(email, "-DECMPFS-140000\t") == 2);
}

TEST_CASE("e2e-lzfse-max-uncompr-size", "[end-to-end]") {
    /* A stream is decoded up to the limit. raw_stream.lzfse decodes to 5000 bytes, with an address at 2500. */
    auto email = decmpfs_e2e_email({}, 256 * 1024 * 1024, 3000);
    REQUIRE(requireFeature(email, "573440-LZFSE-2500\traw.stream@example.com"));
    email = decmpfs_e2e_email({}, 256 * 1024 * 1024, 2505);
    REQUIRE(count_lines(email, "573440-LZFSE-") == 0);

    email = decmpfs_e2e_email({});      // and back to the default, for the tests after
    REQUIRE(requireFeature(email, "573440-LZFSE-2500\traw.stream@example.com"));
}

TEST_CASE("e2e-decmpfs-max-uncompr-total", "[end-to-end]") {
    /* The first two files are 3000 and 600 bytes. With a limit of 3600 no more files are decoded, and
     * scan_lzfse decodes the LZFSE data of the ones after them on its own. */
    auto email = decmpfs_e2e_email({"-S", "decmpfs_max_uncompr_total=3600"});
    REQUIRE(requireFeature(email, "380928-DECMPFS-1000\ttype7.lzvn@example.com"));
    REQUIRE(requireFeature(email, "389120-DECMPFS-200\ttype7.stored@example.com"));
    REQUIRE(count_lines(email, "-DECMPFS-") == 2);
    REQUIRE(count_lines(email, "-LZFSE-") == 7);

    /* With one byte more, t08_lzvn.txt is decoded too, and all 150000 bytes of it */
    email = decmpfs_e2e_email({"-S", "decmpfs_max_uncompr_total=3601"});
    REQUIRE(requireFeature(email, "393216-DECMPFS-140000\ttype8.lzvn@example.com"));
    REQUIRE(count_lines(email, "-DECMPFS-") == 4);

    /* That makes 153600 bytes, so it takes one byte more than that for t08_stored.bin */
    email = decmpfs_e2e_email({"-S", "decmpfs_max_uncompr_total=153600"});
    REQUIRE(count_lines(email, "-DECMPFS-") == 4);
    email = decmpfs_e2e_email({"-S", "decmpfs_max_uncompr_total=153601"});
    REQUIRE(requireFeature(email, "413696-DECMPFS-66036\ttype8.stored@example.com"));
    REQUIRE(count_lines(email, "-DECMPFS-") == 5);

    /* Each page has the whole limit. The second page starts with t11_stored.txt, which is 600 bytes, and
     * t12_lzfse.txt, which crosses the limit. */
    email = decmpfs_e2e_email({"-S", "decmpfs_max_uncompr_total=3600", "-G", "491520"});
    REQUIRE(requireFeature(email, "389120-DECMPFS-200\ttype7.stored@example.com"));
    REQUIRE(requireFeature(email, "491520-DECMPFS-200\ttype11.stored@example.com"));
    REQUIRE(requireFeature(email, "495616-DECMPFS-140000\ttype12.chunk2@example.com"));
    REQUIRE(count_lines(email, "-DECMPFS-") == 6);

    email = decmpfs_e2e_email({});      // and back to the default, for the tests after
    REQUIRE(count_lines(email, "-DECMPFS-") == 12);
}

TEST_CASE("e2e-lzfse-max-uncompr-total", "[end-to-end]") {
    /* Without scan_decmpfs, the first two streams decode to 3000 bytes each and the third to 65536. With a
     * limit of 6000 only the first two are decoded, and with one byte more all of the third is too. */
    auto email = decmpfs_e2e_email({"-x", "decmpfs", "-S", "lzfse_max_uncompr_total=6000"});
    REQUIRE(requireFeature(email, "485734-LZFSE-1000\tin.the.slack@example.com"));
    REQUIRE(requireFeature(email, "487440-LZFSE-1000\ttype11.lzfse@example.com"));
    REQUIRE(count_lines(email, "-LZFSE-") == 2);
    email = decmpfs_e2e_email({"-x", "decmpfs", "-S", "lzfse_max_uncompr_total=6001"});
    REQUIRE(requireFeature(email, "495632-LZFSE-10000\ttype12.chunk0@example.com"));
    REQUIRE(count_lines(email, "-LZFSE-") == 3);

    email = decmpfs_e2e_email({"-x", "decmpfs"});   // and back to the default, for the tests after
    REQUIRE(count_lines(email, "-LZFSE-") == 7);
}

/* size bytes of decmpfs_apfs.raw from pos on */
static std::string decmpfs_apfs_bytes(size_t pos, size_t size)
{
    std::ifstream image(test_dir() / "decmpfs_apfs.raw", std::ios::binary);
    std::string bytes(size, 0);
    image.seekg(pos);
    REQUIRE(image.read(bytes.data(), size));
    return bytes;
}

/* An LZFSE block of 40000 literals and no matches, so they are decoded but not written */
static const std::string LITERALS_BLOCK = [] {
    const auto block = lzfse_block(40000, 0, 0, std::vector<uint8_t>(8, 0));
    return std::string(block.begin(), block.end());
}();

/* Run bulk_extractor on input with the limit (decmpfs_max_uncompr_total, lzfse_max_uncompr_total or
 * gzip_max_uncompr_total) set to total, and return how many lines of email.txt contain feature */
static long count_with_total(const std::string &input, const std::string &limit, size_t total,
                             const std::string &feature)
{
    const auto fname = NamedTemporaryDirectory() / "input.raw";
    std::ofstream(fname, std::ios::binary) << input;
    return count_lines(decmpfs_e2e_email({"-S", limit + "=" + std::to_string(total)}, 256 * 1024 * 1024,
                                         256 * 1024 * 1024, fname), feature);
}

TEST_CASE("e2e-decmpfs-max-uncompr-total-damaged", "[end-to-end]") {
    /* Decoding a file that turns out to be damaged counts too. A good file follows each of these: */
    const std::string size1("\x01\0\0\0\0\0\0\0", 8);
    std::string matches("\x40\x01 ");   // LZVN: a space, 3 bytes that repeat it, and then 271 at a time
    for (int k = 0; k < 250; k++) {
        matches += "\xF0\xFF";
    }
    for (const auto &[damaged, total] : std::vector<std::pair<std::string, size_t>>{
             /* t11_lzfse.txt's data, which decodes to 3000 bytes, with a size of 3001 in the header */
             {std::string("fpmc\x0B\0\0\0\xB9\x0B\0\0\0\0\0\0", 16) + decmpfs_apfs_bytes(487440, 432), 3000},
             /* LZFSE data that decodes to 40000 literals and writes none */
             {std::string("fpmc\x0B\0\0\0", 8) + size1 + LITERALS_BLOCK, 40000},
             /* 3000 LZVN opcodes that do nothing */
             {std::string("fpmc\x07\0\0\0", 8) + size1 + std::string(3000, '\x0E'), 3000},
             /* with a size over 64 KiB in the header: the same literals fail in the first decode, into 64 KiB, ... */
             {std::string("fpmc\x0B\0\0\0\0\0\x02\0\0\0\0\0", 16) + LITERALS_BLOCK, 40000},
             /* ... and these 67754 bytes fill it, and are decoded again */
             {std::string("fpmc\x07\0\0\0\0\0\x02\0\0\0\0\0", 16) + matches +
                  std::string("\x06\0\0\0\0\0\0\0", 8), 65536 + 67754}}) {
        const std::string input = damaged + std::string("fpmc\x0B\0\0\0\x1B\0\0\0\0\0\0\0", 16) +
                                  "\xFF" " after.damaged@example.com ";
        REQUIRE(count_with_total(input, "decmpfs_max_uncompr_total", total, "-DECMPFS-") == 0);
        REQUIRE(count_with_total(input, "decmpfs_max_uncompr_total", total + 1,
                                 "-DECMPFS-1\tafter.damaged@example.com") == 1);
    }
    decmpfs_e2e_email({});              // back to the default limit, for the tests after
}

TEST_CASE("e2e-lzfse-max-uncompr-total-damaged", "[end-to-end]") {
    /* Decoding a stream that turns out to be damaged counts too. A good stream follows each of these: */
    for (const auto &[damaged, total] : std::vector<std::pair<std::string, size_t>>{
             {decmpfs_apfs_bytes(573440, 383), 5000},   // raw_stream.lzfse without its end marker
             /* a stored block of 70000 bytes, with an address: up to 65536 bytes of output first, and then whole */
             {std::string("bvx-\x70\x11\x01\0", 8) + " in.damaged@example.com " + std::string(69976, '.'),
              65544 + 70008},
             {LITERALS_BLOCK, 40000},                   // 40000 literals, of which it writes none
             {std::string("bvx-\0\0\0\0bvx-\0\0\0\0", 16), 16}}) {   // two empty blocks
        const std::string input = damaged + "    " + std::string("bvx-\x1B\0\0\0", 8) +
                                  " after.damaged@example.com " + "bvx$";
        REQUIRE(count_with_total(input, "lzfse_max_uncompr_total", total, "-LZFSE-") == 0);
        REQUIRE(count_with_total(input, "lzfse_max_uncompr_total", total + 1,
                                 "-LZFSE-1\tafter.damaged@example.com") == 1);
    }
    decmpfs_e2e_email({});              // back to the default limit, for the tests after
}

TEST_CASE("e2e-lzfse-too-many-symbols", "[end-to-end]") {
    /* A stream with more literals and matches than its output needs is cut off before the block that brings
     * it there, and the rest is decoded as another stream. With a limit of 1000 bytes of output, that is the
     * second of these independently decodable blocks of literals. */
    const auto input = NamedTemporaryDirectory() / "symbols.raw";
    const std::string end = "bvx$";
    std::ofstream(input, std::ios::binary)
        << std::string("bvx-\x1B\0\0\0", 8) << " before.block@example.com  " << LITERALS_BLOCK << LITERALS_BLOCK
        << std::string("bvx-\x1B\0\0\0", 8) << " after.blocks@example.com  " << end;
    auto email = decmpfs_e2e_email({}, 256 * 1024 * 1024, 1000, input);
    REQUIRE(requireFeature(email, "0-LZFSE-1\tbefore.block@example.com"));
    REQUIRE(requireFeature(email, std::to_string(35 + LITERALS_BLOCK.size()) + "-LZFSE-1\tafter.blocks@example.com"));
    email = decmpfs_e2e_email({}, 256 * 1024 * 1024, 256 * 1024 * 1024, input);    // and back to the default
    REQUIRE(requireFeature(email, "0-LZFSE-1\tbefore.block@example.com"));
    REQUIRE(requireFeature(email, "0-LZFSE-28\tafter.blocks@example.com"));
}

TEST_CASE("e2e-lzfse-stored-block-over-limit", "[end-to-end]") {
    /* A stream whose first block is stored and alone fills lzfse_max_uncompr_size would decode to a copy
     * of bytes that are scanned anyway, so it is not decoded. The input is one stored block of 6000
     * bytes with an address at 100, and the end of the stream. */
    const auto input = NamedTemporaryDirectory() / "stored.raw";
    std::string data(6000, ' ');
    const std::string address = "stored.block@example.com";
    data.replace(100, address.size(), address);
    std::ofstream input_file(input, std::ios::binary);
    input_file << "bvx-" << std::string("\x70\x17\x00\x00", 4) << data << "bvx$";
    input_file.close();

    auto email = decmpfs_e2e_email({}, 256 * 1024 * 1024, 4096, input);
    REQUIRE(requireFeature(email, "108\tstored.block@example.com"));
    REQUIRE(count_lines(email, "-LZFSE-") == 0);
    email = decmpfs_e2e_email({}, 256 * 1024 * 1024, 256 * 1024 * 1024, input);    // and back to the default
    REQUIRE(requireFeature(email, "0-LZFSE-100\tstored.block@example.com"));
}



TEST_CASE("e2e-email_test", "[end-to-end]") {
#ifndef HAVE_LIBEWF
    SUCCEED("libewf not available; skipping E01 end-to-end test");
    return;
#endif
    if (getenv_debug("DEBUG_FAST")){
        std::cerr << "DEBUG_FAST set; skipping e2e-email_test" << std::endl;
        return;
    }

    std::filesystem::path inpath = test_dir() / "email_test.E01";
    if (!std::filesystem::exists(inpath)) {
        SUCCEED("email_test.E01 fixture unavailable; skipping E01 end-to-end test");
        return;
    }
    std::string inpath_string = inpath.string();
    std::filesystem::path outdir = NamedTemporaryDirectory();
    std::string outdir_string = outdir.string();
    std::stringstream ss;
    const char *argv[] = {"bulk_extractor", notify(), "-1qo",outdir_string.c_str(), inpath_string.c_str(), nullptr};
    int ret = run_be(ss, std::cerr,argv);
    REQUIRE( ret==0 );

    /* Verify that every email address is found from user0@company.com through user49993@company.com.
     * This will check the margins and the reading of multi-segment E01 files - sometimes the email address
     * is split across E01 chunks. Remember, the email addresses may not be sorted.
     */

    std::filesystem::path email_feature_file = outdir / "email.txt";
    std::ifstream inFile( email_feature_file );
    std::string line;
    std::unordered_set<std::string> seen;
    while (std::getline(inFile, line)) {
        if (line[0]!='#') {
            auto words = split(line, '\t');
            REQUIRE( words.size() == 3);
            REQUIRE( starts_with(words[1], "user") );
            seen.insert(words[1]);
        }
    }
    for ( int i=0;i<=49993; i++) {
        std::string email = std::string("user") + std::to_string(i) + std::string("@company.com");
        if ( seen.find(email) == seen.end()) {
            std::cerr << "not in " << email_feature_file << ": "  << email << std::endl;
            REQUIRE( seen.find(email) != seen.end());
        }
    }
}



/****************************************************************
 * Test restarter
 */

TEST_CASE("restarter", "[restarter]") {
    scanner_config   sc;   // config for be20_api
    sc.input_fname = test_dir() / "1mb_fat32.dmg";
    sc.outdir = NamedTemporaryDirectory();

    std::filesystem::path ie_xml = test_dir() / "interrupted_report.xml";
    std::filesystem::path out_xml = sc.outdir / "report.xml";

    REQUIRE( std::filesystem::exists( ie_xml ));

    std::filesystem::copy(ie_xml, out_xml);
    REQUIRE( std::filesystem::exists( out_xml ));

    /* make sure it is writable */
    std::filesystem::permissions(out_xml, std::filesystem::perms::owner_all, std::filesystem::perm_options::add);

    Phase1::Config   cfg;  // config for the image_processing system
    bulk_extractor_restarter r(sc, cfg);

    REQUIRE( std::filesystem::exists( out_xml ) == true); // because it has not been renamed yet
    const auto restart = r.restart();
    REQUIRE( std::filesystem::exists( out_xml ) == false); // because now it has been renamed
    REQUIRE(restart.archived_report.parent_path() == sc.outdir);
    REQUIRE(restart.archived_report.filename().string().rfind("report.xml.", 0) == 0);
    REQUIRE(restart.skipped_pages == cfg.seen_page_ids.size());
    REQUIRE(restart.skipped_pages > 0);
    REQUIRE( cfg.seen_page_ids.find("369098752") != cfg.seen_page_ids.end() );
    REQUIRE( cfg.seen_page_ids.find("369098752+") == cfg.seen_page_ids.end() );
}


/****************************************************************
 * Test restarter
 ** test sbufs (which is this here?
 */

/****************************************************************/
TEST_CASE("image_process", "[phase1]") {
    std::unique_ptr<image_process> p;
    REQUIRE_THROWS_AS( p = image_process::open( "no-such-file", false, 65536, 65536), image_process::NoSuchFile);
    REQUIRE_THROWS_AS( p = image_process::open( "no-such-file", false, 65536, 65536), image_process::NoSuchFile);
    p = image_process::open( test_dir() / "test_json.txt", false, 65536, 65536);
    REQUIRE( p != nullptr );
    int times = 0;

    for(auto it = p->begin(); it!=p->end(); ++it){
        REQUIRE( times==0 );
        sbuf_t *sbufp = it.sbuf_alloc();

        REQUIRE( sbufp->bufsize == 79 );
        REQUIRE( sbufp->pagesize == 79 );
        delete sbufp;
        times += 1;
    }
    REQUIRE(times==1);

    const std::filesystem::path split_dir = NamedTemporaryDirectory();
    const std::filesystem::path split0 = split_dir / "split%image.000";
    const std::filesystem::path split1 = split_dir / "split%image.001";
    {
        std::ofstream(split0, std::ios::binary) << "a";
        std::ofstream(split1, std::ios::binary) << "bc";
    }
    auto split = image_process::open(split0, false, 65536, 65536);
    REQUIRE(split->image_size() == 3);

#ifdef HAVE_LIBEWF
    const std::filesystem::path e01_dir = NamedTemporaryDirectory();
    const std::filesystem::path lower_e01 = e01_dir / "CFReDS001.e01";
    std::filesystem::copy_file(test_dir() / "CFReDS001.E01", lower_e01);
    auto e01 = image_process::open(lower_e01, false, 65536, 65536);
    REQUIRE(e01 != nullptr);
    REQUIRE_THROWS_AS(image_process::open(e01_dir, true, 65536, 65536), image_process::FoundDiskImage);
#endif
}

#if defined(__linux__)
// Linux makes truncation visible to an already-open descriptor.  APFS retains
// the old view, so this real short-read test cannot run on macOS.
TEST_CASE("image_process short raw read", "[phase1]") {
    constexpr size_t page_size = 128 * 1024;
    constexpr size_t image_size = 4 * page_size;
    constexpr size_t short_size = page_size + page_size / 2;
    const auto dir = NamedTemporaryDirectory();
    const auto image = dir / "short.raw";
    {
        std::ofstream out(image, std::ios::binary);
        out << std::string(image_size, 'a');
    }

    process_raw reader(image, page_size, page_size);
    REQUIRE(reader.open() == 0);
    std::filesystem::resize_file(image, short_size);
    REQUIRE(std::filesystem::file_size(image) == short_size);

    auto it = reader.begin();
    std::unique_ptr<sbuf_t> sbuf(it.sbuf_alloc());
    REQUIRE(sbuf->bufsize == short_size);
    REQUIRE(sbuf->pagesize == page_size);
    REQUIRE(sbuf->asString() == std::string(short_size, 'a'));
}
#endif

#ifdef HAVE_LIBEWF
TEST_CASE("image_process short EWF read", "[phase1]") {
    class partial_ewf_reader final : public process_ewf {
        size_t max_read;

    public:
        partial_ewf_reader(std::filesystem::path image, size_t page_size, size_t margin_, size_t max_read_)
            : process_ewf(image, page_size, margin_), max_read(max_read_) {}

        ssize_t pread(void *buf, size_t bytes, uint64_t offset) const override {
            if (max_read == 0) return 0;
            return process_ewf::pread(buf, std::min(bytes, max_read), offset);
        }
    };

    constexpr size_t page_size = 4096;
    constexpr size_t short_size = 2048;
    const auto image = test_dir() / "CFReDS001.E01";
    partial_ewf_reader reader(image, page_size, page_size, short_size);
    REQUIRE(reader.open() == 0);

    std::vector<uint8_t> expected(short_size);
    REQUIRE(reader.process_ewf::pread(expected.data(), expected.size(), 0) == short_size);

    auto it = reader.begin();
    std::unique_ptr<sbuf_t> sbuf(it.sbuf_alloc());
    REQUIRE(sbuf->bufsize == short_size);
    REQUIRE(sbuf->pagesize == short_size);
    REQUIRE(sbuf->asString() == std::string(expected.begin(), expected.end()));

    auto end = reader.end();
    REQUIRE(end.sbuf_alloc() == nullptr);
    REQUIRE(end.eof);

    partial_ewf_reader eof_reader(image, page_size, page_size, 0);
    REQUIRE(eof_reader.open() == 0);
    auto eof = eof_reader.begin();
    REQUIRE(eof.sbuf_alloc() == nullptr);
    REQUIRE(eof.eof);
}
#endif

/****************************************************************
 ** Test the path printer
 **/
TEST_CASE("path-printer-interactive-and-http", "[path_printer]") {
    scanner_config sc;
    sc.input_fname = test_dir() / "test_hello.512b.gz";
    sc.enable_all_scanners();
    sc.allow_recurse = true;

    scanner_set ss(sc, feature_recorder_set::flags_disabled(), nullptr);
    ss.add_scanners(scanners_builtin);
    ss.add_scanner([](scanner_params &sp) {
        if (sp.phase == scanner_params::PHASE_INIT) sp.info->set_name("allocfail");
        if (sp.phase == scanner_params::PHASE_SCAN) throw std::bad_alloc();
    });
    ss.apply_scanner_commands();

    auto reader = image_process::open( sc.input_fname, false, 65536, 65536 );
    std::stringstream str;
    class path_printer pp(ss, reader.get(), str);

    std::istringstream interactive("0-ALLOCFAIL-0\n512-GZIP-0\n.\n");
    pp.process_interactive(interactive);
    REQUIRE(str.str() == "Path Interactive Mode: (enter '.' to abort)\n"
                         "Insufficient memory to replay path\n"
                         "0000: 6865 6c6c 6f40 776f 726c 642e 636f 6d0a hello@world.com.\n");
    str.str("");

    // The 501 at the end is the answer to the end of the input.
    std::istringstream http("GET /0-ALLOCFAIL-0 HTTP/1.1\r\n\r\n"
                            "GET 512-GZIP-0 HTTP/1.1\r\nRange: bytes=0-15\r\n\r\n");
    pp.process_http(http);
    REQUIRE(str.str() == "HTTP/1.1 503 Insufficient memory\r\nContent-Length: 0\r\n\r\n"
                         "Content-Length: 16\r\n"
                         "Content-Range: bytes 0-15\r\n"
                         "X-Range-Available: bytes 0-15\r\n"
                         "\r\n"
                         "hello@world.com\n"
                         "HTTP/1.1 501 Method not implemented\r\n"
                         "\r\n");
}

TEST_CASE("path-printer1", "[path_printer]") {
    scanner_config sc;
    sc.input_fname = test_dir() / "test_hello.512b.gz";
    sc.enable_all_scanners();
    sc.allow_recurse = true;

    scanner_set ss(sc, feature_recorder_set::flags_disabled(), nullptr);
    ss.add_scanners(scanners_builtin);
    ss.apply_scanner_commands();

    auto reader = image_process::open( sc.input_fname, false, 65536, 65536 );
    std::stringstream str;
    class path_printer pp(ss, reader.get(), str);
    pp.process_path("512-GZIP-0/h");    // create a hex dump

    REQUIRE(str.str() == "0000: 6865 6c6c 6f40 776f 726c 642e 636f 6d0a hello@world.com.\n");
    str.str("");

    pp.process_path("512-GZIP-2/r");    // create a hex dump with a different path and the /r
    REQUIRE( str.str() == "14\r\nllo@world.com\n" );
}

/* Compress data into one gzip stream */
static std::string gzip_compress(const std::string &data)
{
    z_stream zs {};
    REQUIRE(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    std::string out(deflateBound(&zs, data.size()), '\0');
    zs.next_in = reinterpret_cast<const Bytef *>(data.data());
    zs.avail_in = static_cast<uInt>(data.size());
    zs.next_out = reinterpret_cast<Bytef *>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    REQUIRE(deflate(&zs, Z_FINISH) == Z_STREAM_END);
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

TEST_CASE("e2e-gzip-max-uncompr-total", "[end-to-end]") {
    /* size bytes of spaces with an address 1000 bytes before the end */
    const auto text = [](size_t size, const std::string &address) {
        return std::string(size - 1000, ' ') + address + std::string(1000 - address.size(), ' ');
    };
    /* Three gzip streams that decompress to 3000, 3000 and 65536 bytes. With a limit of 6000 only the first two
     * are decompressed, and with one byte more all of the third is too. */
    const auto three_streams = [&text](const std::string &name) {
        return gzip_compress(text(3000, name + ".first@example.com")) +
               gzip_compress(text(3000, name + ".second@example.com")) +
               gzip_compress(text(65536, name + ".third@example.com"));
    };
    const std::string streams = three_streams("page1");
    REQUIRE(count_with_total(streams, "gzip_max_uncompr_total", 6000, "-GZIP-") == 2);
    REQUIRE(count_with_total(streams, "gzip_max_uncompr_total", 6001, "-GZIP-64536\tpage1.third@example.com") == 1);

    /* Each page has the whole limit: with pages of 4096 bytes, the first two of three such streams at the start
     * of the second page are decompressed too. (They hold other addresses, because a buffer whose contents were
     * seen before is skipped.) */
    const auto pages = NamedTemporaryDirectory() / "pages.raw";
    std::ofstream(pages, std::ios::binary) << streams + std::string(4096 - streams.size(), '\0') +
                                                  three_streams("page2");
    const auto email = decmpfs_e2e_email({"-S", "gzip_max_uncompr_total=6000", "-G", "4096"}, 256 * 1024 * 1024,
                                         256 * 1024 * 1024, pages);
    REQUIRE(requireFeature(email, "4096-GZIP-2000\tpage2.first@example.com"));
    REQUIRE(count_lines(email, "-GZIP-2000\tpage2.second@example.com") == 1);
    REQUIRE(count_lines(email, "-GZIP-") == 4);

    /* So does each decompressed buffer: the first two streams inside a stream that alone decompresses to more
     * than the limit are decompressed too */
    REQUIRE(count_with_total(gzip_compress(streams + std::string(6000, ' ')), "gzip_max_uncompr_total", 6000,
                             "-GZIP-") == 2);

    /* A damaged stream counts too: this one decompresses to 3000 bytes and then fails its CRC check */
    std::string damaged = gzip_compress(std::string(3000, ' '));
    damaged[damaged.size() - 8] ^= 1;   // the CRC-32 in the trailer
    const std::string input = damaged + gzip_compress(text(3000, "after.damaged@example.com"));
    REQUIRE(count_with_total(input, "gzip_max_uncompr_total", 3000, "-GZIP-") == 0);
    REQUIRE(count_with_total(input, "gzip_max_uncompr_total", 3001, "-GZIP-2000\tafter.damaged@example.com") == 1);

    /* and back to the default, for the tests after */
    REQUIRE(count_with_total(streams, "gzip_max_uncompr_total", 1073741824, "-GZIP-") == 3);
}

TEST_CASE("path-printer-stops-after-printing", "[path_printer]") {
    /* A path is printed once, although the gzip scanner would go on to decode and print the second stream */
    const auto print_path = [](const std::string &data, const std::string &path, const PrintOptions *options = nullptr) {
        const auto input = NamedTemporaryDirectory() / "input.raw";
        std::ofstream input_file(input, std::ios::binary);
        input_file.write(data.data(), data.size());
        input_file.close();

        scanner_config sc;
        sc.input_fname = input;
        sc.enable_all_scanners();
        sc.allow_recurse = true;

        scanner_set ss(sc, feature_recorder_set::flags_disabled(), nullptr);
        ss.add_scanners(scanners_builtin);
        ss.apply_scanner_commands();

        auto reader = image_process::open( sc.input_fname, false, 65536, 65536 );
        std::stringstream str;
        class path_printer pp(ss, reader.get(), str);
        if (options) pp.display_path(path, *options);
        else pp.process_path(path);
        return str.str();
    };
    std::ifstream gzip_file(test_dir() / "test_hello.gz", std::ios::binary);
    const std::string gzip((std::istreambuf_iterator<char>(gzip_file)),
                           std::istreambuf_iterator<char>());
    /* Two copies of test_hello.gz, and an offset after the gzip step */
    REQUIRE( print_path(gzip + gzip, "0-GZIP-2/r") == "14\r\nllo@world.com\n" );
    /* Two gzip streams that each hold test_hello.gz, and two gzip steps */
    const std::string nested = gzip_compress(gzip);
    REQUIRE( print_path(nested + nested, "0-GZIP-0-GZIP-0/r") == "16\r\nhello@world.com\n" );
    PrintOptions limited;
    limited.print_mode = PrintOptions::MODE_RAW;
    limited.decoded_bytes_remaining = gzip.size() + 15;
    REQUIRE_THROWS_AS(print_path(nested, "0-GZIP-0-GZIP-0", &limited), PrintOptions::limit_exceeded);
    ++limited.decoded_bytes_remaining;
    REQUIRE(print_path(nested, "0-GZIP-0-GZIP-0", &limited) == "16\r\nhello@world.com\n");
}

TEST_CASE("path-printer-decmpfs", "[path_printer]") {
    scanner_config sc;
    sc.input_fname = test_dir() / "decmpfs_apfs.raw";
    sc.enable_all_scanners();
    sc.allow_recurse = true;
    /* A limit set by an earlier test stays set, so set all four, as decmpfs_e2e_email() does */
    sc.set_config("decmpfs_max_uncompr_size", std::to_string(256 * 1024 * 1024));
    sc.set_config("lzfse_max_uncompr_size", std::to_string(256 * 1024 * 1024));
    sc.set_config("decmpfs_max_uncompr_total", "1073741824");
    sc.set_config("lzfse_max_uncompr_total", "1073741824");

    scanner_set ss(sc, feature_recorder_set::flags_disabled(), nullptr);
    ss.add_scanners(scanners_builtin);
    ss.apply_scanner_commands();

    auto reader = image_process::open( sc.input_fname, false, 65536, 65536 );
    std::stringstream str;
    class path_printer pp(ss, reader.get(), str, reader->pagesize + reader->margin);
    for (const auto &[path, printed] : std::vector<std::pair<std::string, std::string>>{
             {"380928-DECMPFS-1000:22/r", "22\r\ntype7.lzvn@example.com"},        // type 7
             {"483328-DECMPFS-9000:23/r", "23\r\ntype8.slack@example.com"},       // type 8
             {"413696-DECMPFS-66036:24/r", "24\r\ntype8.stored@example.com"},     // second chunk after 64 KiB of stored bytes
             {"487424-DECMPFS-1000:24/r", "24\r\ntype11.lzfse@example.com"},      // type 11
             {"495616-DECMPFS-140000:25/r", "25\r\ntype12.chunk2@example.com"},   // type 12, in its third chunk
             {"485734-LZFSE-1000:24/r", "24\r\nin.the.slack@example.com"}}) {     // the stream in t08_slack.txt's slack
        str.str("");
        pp.process_path(path);
        REQUIRE(str.str() == printed);
    }

    PrintOptions options;
    options.print_mode = PrintOptions::MODE_RAW;
    options.content_length = 23;
    options.decoded_bytes_remaining = 19999;
    REQUIRE_THROWS_AS(pp.display_path("483328-DECMPFS-9000", options), PrintOptions::limit_exceeded);
    ++options.decoded_bytes_remaining; // exact size of the single-chunk t08_slack.txt
    str.str("");
    pp.display_path("483328-DECMPFS-9000", options);
    REQUIRE(str.str() == "23\r\ntype8.slack@example.com");
}

TEST_CASE("path-printer-retries-zip-entry", "[path_printer]") {
    scanner_config sc;
    sc.outdir = NamedTemporaryDirectory();
    sc.input_fname = test_dir() / "testfilex.docx";
    scanner_set ss(sc, feature_recorder_set::flags_disabled(), nullptr);
    ss.add_scanners(scanners_builtin);
    ss.apply_scanner_commands();
    auto reader = image_process::open(sc.input_fname, false, 65536, 65536);
    std::stringstream output;
    path_printer printer(ss, reader.get(), output);
    std::istringstream requests("GET /0-ZIP-999999 HTTP/1.1\r\n\r\n"
                                "GET /0-ZIP-0 HTTP/1.1\r\nRange: bytes=0-4\r\n\r\n"
                                "GET /0-ZIP-0 HTTP/1.1\r\nRange: bytes=0-4\r\n\r\n");
    const auto initial_buffers = sbuf_t::sbuf_count.load();
    printer.process_http(requests);
    REQUIRE(sbuf_t::sbuf_count.load() == initial_buffers);
    REQUIRE_FALSE(std::filesystem::exists(sc.outdir / "zip_carved"));
    const auto response = output.str();
    REQUIRE(response.find("404 Path unavailable") != std::string::npos);
    const auto first = response.find("<?xml");
    REQUIRE(first != std::string::npos);
    REQUIRE(response.find("<?xml", first + 5) != std::string::npos);
}

TEST_CASE("replay-long-stored-lzfse", "[path_printer]") {
    const auto input = NamedTemporaryDirectory() / "long-stream.raw";
    const std::string marker = "stored.lzfse@example.com";
    std::string payload(32768, ' ');
    payload.replace(24000, marker.size(), marker);
    std::ofstream(input, std::ios::binary) << "padding" << std::string("bvx-\0\x80\0\0", 8) << payload << "bvx$";

    const std::string filename = input.string();
    const char *args[] = {"bulk_extractor", "-x", "lzfse", "-G", "16k", "-g", "20k",
                          "-p", "7-LZFSE-24000:24/r", filename.c_str(), nullptr};
    std::stringstream output;
    REQUIRE(run_be(output, std::cerr, args) == 0);
    REQUIRE(output.str() == "24\r\n" + marker);

    scanner_config sc;
    sc.max_depth = 1;
    scanner_set ss(sc, feature_recorder_set::flags_disabled(), nullptr);
    ss.add_scanners(scanners_builtin);
    ss.apply_scanner_commands();
    auto reader = image_process::open(input, false, 16384, 20480);
    output.str("");
    path_printer printer(ss, reader.get(), output, reader->pagesize + reader->margin);
    PrintOptions limited;
    limited.decoded_bytes_remaining = payload.size() - 1;
    REQUIRE_THROWS_AS(printer.display_path("7-LZFSE-24000", limited), PrintOptions::limit_exceeded);
    std::istringstream requests("GET /7-LZFSE-0-LZFSE-0 HTTP/1.1\r\n\r\n"
                                "GET /0-LZFSE-24000 HTTP/1.1\r\n\r\n"
                                "GET /7-LZFSE-24000 HTTP/1.1\r\nRange: bytes=0-23\r\n\r\n");
    printer.process_http(requests);
    REQUIRE(output.str() == "HTTP/1.1 413 Replay limit exceeded\r\nContent-Length: 0\r\n\r\n"
                            "HTTP/1.1 404 Path unavailable\r\nContent-Length: 0\r\n\r\n"
                            "Content-Length: 24\r\nContent-Range: bytes 0-23\r\n"
                            "X-Range-Available: bytes 0-8767\r\n\r\n" + marker +
                            "HTTP/1.1 501 Method not implemented\r\n\r\n");
}
