// https://github.com/catchorg/Catch2/blob/master/docs/tutorial.md#top
#define CATCH_CONFIG_MAIN
#define CATCH_CONFIG_CONSOLE_WIDTH 120
#define DO_NOT_USE_WMAIN

/****************************************************************
 * test_be1.cpp:
 * - Support functions for C++ self test
 * - Test cases for individual scanners (in alphabetical order)
 ****************************************************************/

/* Copyright (C) 2021-2023 Simson L. Garfinkel */


#include "config.h"

#include <cstdint>
#include <cctype>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <filesystem>
#include <cstdio>
#include <iterator>
#include <limits>
#include <map>
#include <stdexcept>
#include <unistd.h>
#include <string>
#include <string_view>
#include <sstream>
#include <vector>

#include "be20_api/catch.hpp"

#ifdef HAVE_MACH_O_DYLD_H
#include "mach-o/dyld.h"         // Needed for _NSGetExecutablePath
#endif

#include "dfxml_cpp/src/dfxml_writer.h"
#include "be20_api/path_printer.h"
#include "be20_api/scanner_set.h"
#include "be20_api/utils.h"             // needs config.h

#include "bulk_extractor.h"
#include "base64_forensic.h"
#include "bulk_extractor_restarter.h"
#include "bulk_extractor_scanners.h"
#include "exif_reader.h"
#include "image_process.h"
#include "jpeg_validator.h"
#include "lzfse_decoder.h"
#include "phase1.h"
#include "notify_thread.h"
#include "sbuf_decompress.h"
#include "scan_aes.h"
#include "scan_base64.h"
#include "scan_decmpfs.h"
#include "scan_email.h"
#include "scan_msxml.h"
#include "scan_net.h"
#include "scan_pdf.h"
#include "scan_zip.h"
#include "scan_vcard.h"
#include "scan_vin.h"
#include "scan_wordlist.h"

#include "test_be.h"

const std::string JSON1 {"[{\"1\": \"one@company.com\"}, {\"2\": \"two@company.com\"}, {\"3\": \"two@company.com\"}]"};
const std::string JSON2 {"[{\"1\": \"one@base64.com\"}, {\"2\": \"two@base64.com\"}, {\"3\": \"three@base64.com\"}]\n"};

bool debug = false;

TEST_CASE("directory_scan_skips_symlinks", "[image_process]")
{
    const auto root = NamedTemporaryDirectory();
    std::filesystem::create_directory(root / "nested");
    std::ofstream(root / "nested" / "first.txt") << "first";
    std::ofstream(root / "second.txt") << "second";
    std::filesystem::create_symlink(root / "nested" / "first.txt", root / "duplicate.txt");
    std::filesystem::create_directory_symlink(root, root / "nested" / "cycle");

    const auto image = image_process::open(root, true, 0, 0);
    REQUIRE(image->image_size() == 2);
    const auto pos0 = image->get_pos0(image->begin());
    REQUIRE(pos0.path == (root / "nested" / "first.txt").string());
    REQUIRE(pos0.offset == 0);
    std::filesystem::remove_all(root);
}

TEST_CASE("directory_scan_reads_unicode_filename", "[image_process]")
{
    const auto root = NamedTemporaryDirectory();
    const auto path = root / std::filesystem::u8path(u8"\u00a9_test.txt");
    const std::string contents = "unicode-path@example.com\n";
    std::ofstream(path, std::ios::binary) << contents;

    const auto image = image_process::open(root, true, 0, 0);
    REQUIRE(image->image_size() == 1);
    auto it = image->begin();
    std::unique_ptr<sbuf_t> sbuf(image->sbuf_alloc(it));
    REQUIRE(sbuf->asString() == contents);
    REQUIRE(image->get_pos0(it).path == path.string());

    std::filesystem::remove_all(root);
}

bool has(std::string line, std::string substr)
{
    return line.find(substr) != std::string::npos;
}

TEST_CASE("notify_thread formats byte statistics as MiB", "[notify]")
{
    REQUIRE(notify_thread::format_stat_value("available_memory_bytes", "10485760") == "10 MiB");
    REQUIRE(notify_thread::format_stat_value("available_memory", "1048576") == "1 MiB");
    REQUIRE(notify_thread::format_stat_value("process_memory_bytes", "20971520") == "20 MiB");
    REQUIRE(notify_thread::format_stat_value("max_offset", "2097152") == "2 MiB");
    REQUIRE(notify_thread::format_stat_value("bytes_queued", "1048575") == "0 MiB");
    REQUIRE(notify_thread::format_stat_value("tasks_queued", "12") == "12");
}

TEST_CASE("notify_thread suppresses the duplicate memory statistic", "[notify]")
{
    REQUIRE_FALSE(notify_thread::should_display_stat("available_memory_bytes"));
#ifdef __APPLE__
    REQUIRE_FALSE(notify_thread::should_display_stat("available_memory"));
#else
    REQUIRE(notify_thread::should_display_stat("available_memory"));
#endif
    REQUIRE(notify_thread::should_display_stat("process_memory_bytes"));
    REQUIRE(notify_thread::should_display_stat("bytes_queued"));
}

/* return --notify_async or --notify_main_thread depending on if DEBUG_THREAD_SANITIZER is set or not */
const char *notify()
{
    if (getenv("DEBUG_THREAD_SANITIZER")){
        return "--notify_main_thread";
    } else {
        return "--notify_async";
    }
}

/****************************************************************
 * sbuf tests
 ****************************************************************/
sbuf_t *make_sbuf()
{
    auto sbuf = new sbuf_t("Hello World!");
    return sbuf;
}

/* Test that sbuf data  are not copied when moved to a child.*/
std::atomic<int> counter{0};
const uint8_t *sbuf_buf_loc = nullptr;
void test_process_sbuf(sbuf_t *sbuf)
{
    if (sbuf_buf_loc != nullptr) {
        REQUIRE( sbuf_buf_loc == sbuf->get_buf() );
    }
    delete sbuf;
}

TEST_CASE("sbuf_no_copy", "[threads]") {
    for(int i=0;i<100;i++){
        auto sbuf = make_sbuf();
        sbuf_buf_loc = sbuf->get_buf();
        test_process_sbuf(sbuf);
    }
}

/****************************************************************/



/* We assume that the tests are being run out of bulk_extractor/src/.
 * This returns the directory of the test subdirectory.
 */
std::filesystem::path my_executable()
{
#if defined(HAVE__NSGETEXECUTABLEPATH)
    char path[4096];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) == 0){
        return std::filesystem::path(path);
    }
    throw std::runtime_error("_NSGetExecutablePath failed???\n");
#endif
#if defined(_WIN32)
    char rawPathName[MAX_PATH];
    GetModuleFileNameA(NULL, rawPathName, MAX_PATH);
    return std::filesystem::path(rawPathName);
#endif
#if !defined(HAVE__NSGETEXECUTABLEPATH) && !defined(_WIN32)
    return std::filesystem::canonical("/proc/self/exe");
#endif
}

std::filesystem::path check;
bool check_set = false;

bool check_test_dir(std::filesystem::path test)
{
    std::cout << "check " << test << std::endl;
    if (std::filesystem::exists( test ) &&
        std::filesystem::exists( test / "CFReDS001.E01")) {
        std::cout << "Test directory: " << test << std::endl;
        check = test;
        check_set = true;
        return true;
    }
    return false;
}

/* We assume that the tests are being run out of bulk_extractor/src/.
 * This returns the directory of the test subdirectory.
 */
std::filesystem::path test_dir()
{
    if (check_set) return check;
    // We will set check to a variety of things and then test to see if the subdirectory jpegs exists.
    // If it does, we found the right location

    // if srcdir is set, use that, otherwise use the directory of the executable
    // srcdir is set when we run under autoconf 'make distcheck'
    const char *srcdir = getenv("srcdir");
    if (srcdir) {
        check = std::filesystem::path(srcdir) / "tests";
        if (check_test_dir(check)) return check;
    }
    check = my_executable().parent_path() / "tests";
    if (check_test_dir(check)) return check;

    check = my_executable().parent_path().parent_path().parent_path() / "tests";
    if (check_test_dir(check)) return check;

    check = my_executable().parent_path().parent_path().parent_path() / "src" / "tests";
    if (check_test_dir(check)) return check;

    std::cerr << "Cannot find tests directory.  my_executable:" << my_executable() << std::endl;
    exit(1);
}

sbuf_t *map_file(std::filesystem::path p)
{
    std::filesystem::path dest = test_dir() / p;
    if (std::filesystem::exists( dest )==false) {
        std::cerr << "test_be.cpp:map_file - " << dest << " does not exist." << std::endl;
        std::cerr << "Environment variables:" << std::endl;
        extern char **environ;
        for (char **env = environ; *env != 0; env++) {
            std::cerr << (*env) << std::endl;
        }
    }
    REQUIRE(std::filesystem::exists(dest)==true);
    sbuf_t::debug_range_exception = true;
    return sbuf_t::map_file( dest );
}


/* Requires that a feature in a set of lines */
bool requireFeature(const std::vector<std::string> &lines, const std::string feature)
{
    for (const auto &it : lines) {
        if ( has(it, feature)) return true;
    }
    std::cerr << "feature not found: " << feature << "\nfeatures found (perhaps one of these is the feature you are looking for?):\n";
    for (const auto &it : lines) {
        std::cerr << "  " << it << std::endl;
    }
    return false;
}

static sbuf_t *prefixed_sbuf(const sbuf_t &sbuf, size_t prefix_size)
{
    auto *prefixed = sbuf_t::sbuf_malloc(sbuf.pos0,
                                         sbuf.bufsize + prefix_size,
                                         sbuf.pagesize + prefix_size);
    std::memset(prefixed->malloc_buf(), 0xa5, prefix_size);
    std::memcpy(static_cast<uint8_t *>(prefixed->malloc_buf()) + prefix_size,
                sbuf.get_buf(), sbuf.bufsize);
    return prefixed;
}

static std::map<std::filesystem::path, std::vector<std::string>>
feature_positions(const std::filesystem::path &outdir)
{
    std::map<std::filesystem::path, std::vector<std::string>> positions;
    for (const auto &entry : std::filesystem::directory_iterator(outdir)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".txt") continue;
        auto &file_positions = positions[entry.path().filename()];
        for (const auto &line : getLines(entry.path())) {
            const auto fields = split(line, '\t');
            if (fields.size() < 2 || fields[0].empty() ||
                !std::isdigit(static_cast<unsigned char>(fields[0][0]))) continue;
            file_positions.push_back(fields[0]);
        }
        if (file_positions.empty()) positions.erase(entry.path().filename());
    }
    return positions;
}

bool position_shifted_by(const std::string &before, const std::string &after, size_t delta)
{
    const auto before_parts = split(before, '-');
    const auto after_parts = split(after, '-');
    const auto digits = [](unsigned char ch) { return std::isdigit(ch); };
    if (before_parts.empty() || before_parts.size() != after_parts.size() ||
        before_parts[0].empty() || after_parts[0].empty() ||
        !std::all_of(before_parts[0].begin(), before_parts[0].end(), digits) ||
        !std::all_of(after_parts[0].begin(), after_parts[0].end(), digits) ||
        !std::equal(before_parts.begin() + 1, before_parts.end(), after_parts.begin() + 1)) return false;
    const uint64_t bvalue = std::stoull(before_parts[0]);
    const uint64_t avalue = std::stoull(after_parts[0]);
    return bvalue <= std::numeric_limits<uint64_t>::max() - delta && avalue == bvalue + delta;
}

void verify_shifted_feature_positions(const std::filesystem::path &baseline,
                                      const std::filesystem::path &shifted,
                                      size_t delta)
{
    const auto expected = feature_positions(baseline);
    auto actual = feature_positions(shifted);
    REQUIRE(actual.size() == expected.size());
    for (const auto &[filename, positions] : expected) {
        auto found_file = actual.find(filename);
        REQUIRE(found_file != actual.end());
        auto &shifted_positions = found_file->second;
        REQUIRE(shifted_positions.size() == positions.size());
        for (const auto &position : positions) {
            const auto found = std::find_if(shifted_positions.begin(), shifted_positions.end(),
                                            [&](const auto &shifted_position) {
                                                return position_shifted_by(position, shifted_position, delta);
                                            });
            REQUIRE(found != shifted_positions.end());
            shifted_positions.erase(found);
        }
    }
}

static std::filesystem::path run_scanners(const std::vector<scanner_t *> & scanners, sbuf_t *sbuf)
{
    debug = getenv_debug("DEBUG");

    REQUIRE(sbuf->children == 0);
    feature_recorder_set::flags_t frs_flags;
    frs_flags.pedantic = true;          // for testing
    scanner_config sc;
    sc.outdir           = NamedTemporaryDirectory();
    sc.dedupe_mode = scanner_config::dedupe_mode_t::LEGACY;
    sc.enable_all_scanners();

    scanner_set ss(sc, frs_flags, nullptr);
    for (auto const &it : scanners ){
        ss.add_scanner( it );
    }
    ss.apply_scanner_commands();
    REQUIRE (ss.get_enabled_scanners().size() == scanners.size());

    if (ss.get_enabled_scanners().size()>0){
        std::cerr << "## output in " << sc.outdir << " for " << ss.get_enabled_scanners()[0] << std::endl;
    } else {
        std::cerr << "## output in " << sc.outdir << " but no enabled scanner! " << std::endl;
    }
    ss.phase_scan();
    try {
        ss.schedule_sbuf(sbuf);
    } catch (sbuf_t::range_exception_t &e) {
        std::cerr << "sbuf_t range exception: " << e.what() << std::endl;
        throw std::runtime_error(e.what());
    } catch (scanner_set::NoSuchScanner &e) {
        std::cerr << "no such scanner: " << e.what() << std::endl;
    } catch (std::exception &e) {
        std::cerr << "unknown exception: " << e.what() << std::endl;
        throw e;
    }
    ss.shutdown();
    return sc.outdir;
}

std::filesystem::path test_scanners(const std::vector<scanner_t *> &scanners, sbuf_t *sbuf)
{
    std::array<sbuf_t *, SCANNER_TEST_OFFSETS.size()> inputs {
        sbuf, prefixed_sbuf(*sbuf, SCANNER_TEST_OFFSETS[1])
    };
    std::array<std::filesystem::path, SCANNER_TEST_OFFSETS.size()> outputs;
    for (size_t i = 0; i < inputs.size(); i++) outputs[i] = run_scanners(scanners, inputs[i]);
    verify_shifted_feature_positions(outputs[0], outputs[1], SCANNER_TEST_OFFSETS[1]);
    return outputs[0];
}

std::filesystem::path test_scanner(scanner_t scanner, sbuf_t *sbuf)
{
    // I couldn't figure out how to pass a vector of scanner_t objects...
    std::vector<scanner_t *>scanners = {scanner };
    return test_scanners(scanners, sbuf);
}

TEST_CASE("forensic paths shift only at the top level", "[support]")
{
    CHECK(position_shifted_by("0-GZIP-0", "65-GZIP-0", 65));
    CHECK_FALSE(position_shifted_by("0-GZIP-0", "0-GZIP-65", 65));
}

TEST_CASE("base64_forensic", "[support]") {
    sbuf_t::debug_range_exception = true;
    const char *encoded="SGVsbG8gV29ybGQhCg==";
    const char *decoded="Hello World!\n";
    unsigned char output[64];
    size_t result = b64_pton_forensic(encoded, strlen(encoded), output, sizeof(output));
    REQUIRE( result == strlen(decoded) );
    REQUIRE( strncmp( (char *)output, decoded, strlen(decoded))==0 );
}

TEST_CASE("scan_base64_functions", "[support]" ){
    base64array_initialize();
    sbuf_t sbuf1("W3siMSI6ICJvbmVAYmFzZTY0LmNvbSJ9LCB7IjIiOiAidHdvQGJhc2U2NC5jb20i");
    bool found_equal = false;
    REQUIRE(sbuf_line_is_base64(sbuf1, 0, sbuf1.bufsize, found_equal) == true);
    REQUIRE(found_equal == false);

    sbuf_t sbuf2("W3siMSI6ICJvbmVAYmFzZTY0LmNvbSJ9LCB7IjIiOiAidHdvQGJhc2U2NC5jb20i\n"
                 "fSwgeyIzIjogInRocmVlQGJhc2U2NC5jb20ifV0K");
    REQUIRE(sbuf_line_is_base64(sbuf2, 0, sbuf1.bufsize, found_equal) == true);
    REQUIRE(found_equal == false);

    sbuf_t *sbuf3 = decode_base64(sbuf2, 0, sbuf2.bufsize);
    REQUIRE(sbuf3 != nullptr);
    REQUIRE(sbuf3->bufsize == 78);
    REQUIRE(sbuf3->asString() == JSON2);
    delete sbuf3;
}

/* scan_email.flex checks */
TEST_CASE("scan_email1", "[support]") {
    REQUIRE( extra_validate_email("this@that.com")==true);
    REQUIRE( extra_validate_email("this@that..com")==false);
    auto s1 = sbuf_t("this@that.com");
    auto s2 = sbuf_t("this_that.com");
    REQUIRE( find_host_in_email(s1) == 5);
    REQUIRE( find_host_in_email(s2) == -1);

    auto s3 = sbuf_t("https://domain.com/foobar");
    size_t domain_len = 0;
    REQUIRE( find_host_in_url(s3, &domain_len)==8);
    REQUIRE( domain_len == 10);
}

TEST_CASE("scan_email2", "[support]") {
    /* This is text from a PDF, decompressed */
    auto *sbufp = new sbuf_t("q Q q 72 300 460 420 re W n /Gs1 gs /Cs1 cs 1 sc 72 300 460 420re f 0 sc./Gs2 gs q 1 0 0 -1 72720 cm BT 10 0 0 -10 5 10 Tm /F1.0 1 Tf (plain_text_pdf@textedit.com).Tj ET Q Q");
    auto outdir = test_scanner(scan_email, sbufp);
    auto email_txt = getLines( outdir / "email.txt" );
    REQUIRE( requireFeature(email_txt,"135\tplain_text_pdf@textedit.com"));
}

TEST_CASE("scan_email3", "[support]") {
    auto *sbufp = new sbuf_t("plain_text_pdf@textedit.com");
    auto outdir = test_scanner(scan_email, sbufp);
    auto email_txt = getLines( outdir / "email.txt" );
    REQUIRE( requireFeature(email_txt,"0\tplain_text_pdf@textedit.com"));
}

static std::string valid_email_domain(size_t length)
{
    REQUIRE(length >= 5);
    std::string domain;
    size_t remaining = length - 4; // the final ".com"
    while (remaining > 0) {
        const size_t label_length = std::min<size_t>(63, remaining);
        domain.append(label_length, 'd');
        remaining -= label_length;
        if (remaining == 0) break;
        domain.push_back('.');
        --remaining;
    }
    return domain + ".com";
}

static std::vector<uint8_t> utf16le(const std::string &text)
{
    std::vector<uint8_t> bytes;
    bytes.reserve(text.size() * 2);
    for (const unsigned char ch : text) {
        bytes.push_back(ch);
        bytes.push_back(0);
    }
    return bytes;
}

TEST_CASE("scan_email_length_limits", "[support]") {
    const auto scan = [](const std::string &email) {
        const std::string input = email + " ";
        auto outdir = test_scanner(scan_email, new sbuf_t(input.c_str()));
        return getLines(outdir / "email.txt");
    };

    for (const size_t length : {63U, 64U}) {
        const std::string email(length, 'l');
        const auto lines = scan(email + "@example.com");
        REQUIRE(requireFeature(lines, "0\t" + email + "@example.com"));
    }
    REQUIRE(scan(std::string(65, 'l') + "@example.com").empty());

    const std::string local = "loc";
    for (const size_t length : {252U, 253U}) {
        const std::string email = local + "@" + valid_email_domain(length);
        const auto lines = scan(email);
        REQUIRE(requireFeature(lines, "0\t" + email));
    }
    REQUIRE(scan(local + "@" + valid_email_domain(254)).empty());
}

TEST_CASE("scan_email_utf16_length_limits", "[support]") {
    const auto scan = [](const std::string &email) {
        const auto bytes = utf16le(email + " ");
        auto outdir = test_scanner(scan_email, new sbuf_t(pos0_t(), bytes.data(), bytes.size()));
        return getLines(outdir / "email.txt");
    };

    const std::string local(64, 'l');
    REQUIRE_FALSE(scan(local + "@example.com").empty());
    REQUIRE(scan(std::string(65, 'l') + "@example.com").empty());
    REQUIRE_FALSE(scan("loc@" + valid_email_domain(253)).empty());
    REQUIRE(scan("loc@" + valid_email_domain(254)).empty());
}

TEST_CASE("scan_email4", "[support]") {
    std::vector<scanner_t *>scanners = {scan_email, scan_pdf };
    auto *sbufp = map_file("nps-2010-emails.100k.raw");
    auto outdir = test_scanners(scanners, sbufp);
    auto email_txt = getLines( outdir / "email.txt" );
    REQUIRE( requireFeature(email_txt,"80896\tplain_text@textedit.com"));
    REQUIRE( requireFeature(email_txt,"70727-PDF-0\tplain_text_pdf@textedit.com\t"));
    REQUIRE( requireFeature(email_txt,"81991-PDF-0\trtf_text_pdf@textedit.com\t"));
    REQUIRE( requireFeature(email_txt,"92231-PDF-0\tplain_utf16_pdf@textedit.com\t"));
}

TEST_CASE("sbuf_decompress_zlib_new", "[support]") {
    auto *sbufp = map_file("test_hello.gz");
    REQUIRE( sbuf_decompress::is_gzip_header( *sbufp, 0) == true);
    REQUIRE( sbuf_decompress::is_gzip_header( *sbufp, 10) == false);
    auto *decomp = sbuf_decompress::sbuf_new_decompress( *sbufp, 1024*1024, "GZIP", sbuf_decompress::mode_t::GZIP, 0 );
    REQUIRE( decomp != nullptr);
    REQUIRE( decomp->asString() == "hello@world.com\n");
    delete decomp;
    delete sbufp;
}

/****************************************************************
 * lzfse_decoder, scan_decmpfs and scan_lzfse
 *
 * decmpfs_apfs.raw and decmpfs_hfs.raw are made by tests/decmpfs_images.py,
 * and tests/decmpfs_images.md says what is in them. The SHA-1 of each decoded
 * file is that of the file as the macOS kernel read it back.
 */

/* An LZFSE block (bvx1, so its header is not compressed) whose literals are all zero bytes, and whose
 * matches all have the length 0, the distance 1 and l_symbol as the symbol for the number of literals
 * before them: 0 is none, 18 is 28 plus a 5-bit number from the payload, 19 is 60 plus an 8-bit one.
 */
std::vector<uint8_t> lzfse_block(uint16_t n_literals, uint16_t n_matches, size_t l_symbol,
                                 const std::vector<uint8_t> &payload, bool distance_table)
{
    std::vector<uint8_t> block(772 + payload.size());    // see lzfse_compressed_block_header_v1
    auto put = [&block](size_t pos, size_t val) {
        block[pos] = val & 0xff;
        block[pos + 1] = val >> 8;
    };
    memcpy(block.data(), "bvx1", 4);
    put(12, n_literals);
    put(16, n_matches);
    put(24, payload.size());
    put(50 + 2 * l_symbol, 64);         // each table gives all of its states to one symbol
    put(90, 64);
    if (distance_table) put(130 + 2 * 1, 256);
    put(258, 1024);                     // every literal state decodes to byte zero
    std::copy(payload.begin(), payload.end(), block.begin() + 772);
    return block;
}

TEST_CASE("lzfse_decoder", "[support]") {
    auto *image = map_file("decmpfs_apfs.raw");
    std::vector<uint8_t> dst(8192);
    size_t src_used = 0;
    size_t dst_used = 0;
    uint64_t symbols = 0;

    /* raw_stream.lzfse: 387 bytes of LZFSE that decode to 5000 */
    const uint8_t *lzfse = image->get_buf() + 573440;
    REQUIRE(lzfse_decoder_lzfse(lzfse, 1000, dst.data(), dst.size(), &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_OK);
    REQUIRE(src_used == 387);
    REQUIRE(dst_used == 5000);
    REQUIRE(std::string(reinterpret_cast<const char *>(dst.data()) + 2500, 22) == "raw.stream@example.com");
    REQUIRE(lzfse_decoder_lzfse(lzfse, 1000, dst.data(), 4999, &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_DST_FULL);
    REQUIRE(dst_used == 4999);
    REQUIRE(lzfse_decoder_lzfse(lzfse, 386, dst.data(), dst.size(), &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_SRC_EMPTY);
    std::vector<uint8_t> bad(lzfse, lzfse + 387);
    bad[3] = 'Z';                       // not the magic number of a block
    REQUIRE(lzfse_decoder_lzfse(bad.data(), bad.size(), dst.data(), dst.size(), &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_ERROR);

    /* What a block that fails has written by then is reported, for each way that its matches can fail: a
     * distance before the start of the output, ... */
    bad[3] = lzfse[3];
    bad[335] = 0x75;
    REQUIRE(lzfse_decoder_lzfse(bad.data(), bad.size(), dst.data(), dst.size(), &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_ERROR);
    REQUIRE(dst_used == 3135);
    /* ... more than the 40000 declared literals (126 complete matches of 315 literals each), ... */
    std::vector<uint8_t> dst2(65536);
    auto block = lzfse_block(40000, 200, 19, std::vector<uint8_t>(144, 0xff));
    REQUIRE(lzfse_decoder_lzfse(block.data(), block.size(), dst2.data(), dst2.size(), &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_ERROR);
    REQUIRE(dst_used == (40000 / 315) * 315);
    /* ... and more bits than there are. How many matches decode before that depends on the bit reader. */
    block = lzfse_block(40000, 10000, 18, std::vector<uint8_t>(8, 0));
    REQUIRE(lzfse_decoder_lzfse(block.data(), block.size(), dst2.data(), dst2.size(), &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_ERROR);
    REQUIRE(dst_used > 1000 * 28);

    /* A bvx1 block has the bit counts of its literals and its matches in the header as 32-bit numbers, at 28
     * and 40. This block decodes, and the stream then has no end marker, but not with a count of INT_MAX. */
    block = lzfse_block(28, 1, 18, std::vector<uint8_t>(8, 0));
    REQUIRE(lzfse_decoder_lzfse(block.data(), block.size(), dst2.data(), dst2.size(), &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_SRC_EMPTY);
    REQUIRE(dst_used == 28);
    for (const size_t pos : {28, 40}) {
        bad = block;
        const std::vector<uint8_t> int_max = {0xff, 0xff, 0xff, 0x7f};
        std::copy(int_max.begin(), int_max.end(), bad.begin() + pos);
        REQUIRE(lzfse_decoder_lzfse(bad.data(), bad.size(), dst2.data(), dst2.size(), &src_used, &dst_used, &symbols) ==
                LZFSE_DECODER_ERROR);
        REQUIRE(dst_used == 0);
    }

    /* t07_lzvn.txt's attribute data: 416 bytes of LZVN that decode to 3000 */
    const uint8_t *lzvn = image->get_buf() + 380928 + 16;
    REQUIRE(lzfse_decoder_lzvn(lzvn, 1000, dst.data(), dst.size(), &src_used, &dst_used) == LZFSE_DECODER_OK);
    REQUIRE(src_used == 416);
    REQUIRE(dst_used == 3000);
    REQUIRE(std::string(reinterpret_cast<const char *>(dst.data()) + 1000, 22) == "type7.lzvn@example.com");
    REQUIRE(lzfse_decoder_lzvn(lzvn, 1000, dst.data(), 2999, &src_used, &dst_used) == LZFSE_DECODER_DST_FULL);
    REQUIRE(dst_used == 2999);
    /* Without all of its 8-byte end marker it does not decode, but the rest counts. So does what comes before
     * an undefined opcode (0x1E), here two literals. */
    REQUIRE(lzfse_decoder_lzvn(lzvn, 415, dst.data(), dst.size(), &src_used, &dst_used) == LZFSE_DECODER_ERROR);
    REQUIRE(src_used == 408);
    REQUIRE(dst_used == 3000);
    const std::vector<uint8_t> undefined_opcode = {0xE2, 'a', 'b', 0x1E, 0, 0, 0, 0, 0, 0, 0, 0};
    REQUIRE(lzfse_decoder_lzvn(undefined_opcode.data(), undefined_opcode.size(), dst.data(), dst.size(), &src_used,
                               &dst_used) == LZFSE_DECODER_ERROR);
    REQUIRE(src_used == 3);
    REQUIRE(dst_used == 2);

    /* sml_m and lrg_m are matches at the previous match distance. Data whose first match is one of them
     * has no distance yet and does not decode, with or without literals before it (0xE2: two literals):
     * at distance 0 the match would copy what was in dst before */
    for (const auto &literals : std::vector<std::vector<uint8_t>>{{}, {0xE2, 'a', 'b'}}) {
        const size_t nliterals = literals.empty() ? 0 : literals.size() - 1;
        for (const auto &[match, match_size] :
             std::vector<std::pair<std::vector<uint8_t>, size_t>>{{{0xF4}, 4}, {{0xF0, 0x00}, 16}}) {
            std::vector<uint8_t> lzvn_data = literals;
            lzvn_data.insert(lzvn_data.end(), match.begin(), match.end());
            lzvn_data.insert(lzvn_data.end(), {0x06, 0, 0, 0, 0, 0, 0, 0}); // end of stream
            REQUIRE(lzfse_decoder_lzvn(lzvn_data.data(), lzvn_data.size(), dst.data(), dst.size(), &src_used,
                                       &dst_used) == LZFSE_DECODER_ERROR);
            REQUIRE(dst_used == nliterals);
            /* the same data as the LZVN block of an LZFSE stream */
            std::vector<uint8_t> stream(12 + lzvn_data.size());
            memcpy(stream.data(), "bvxn", 4);
            stream[4] = nliterals + match_size;
            stream[8] = lzvn_data.size();
            std::copy(lzvn_data.begin(), lzvn_data.end(), stream.begin() + 12);
            stream.insert(stream.end(), {'b', 'v', 'x', '$'});
            REQUIRE(lzfse_decoder_lzfse(stream.data(), stream.size(), dst.data(), dst.size(), &src_used,
                                        &dst_used, &symbols) == LZFSE_DECODER_ERROR);
        }
    }

    /* t11_lzfse.txt's attribute data: an LZFSE stream of one LZVN block, which decodes to 3000 bytes.
     * A capacity stop and an incomplete input must be distinguishable. */
    const uint8_t *lzvn_block = image->get_buf() + 487440;
    REQUIRE(lzfse_decoder_lzfse(lzvn_block, 1000, dst.data(), dst.size(), &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_OK);
    REQUIRE(dst_used == 3000);
    REQUIRE(lzfse_decoder_lzfse(lzvn_block, 300, dst.data(), dst.size(), &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_ERROR);
    const size_t completed_output = dst_used;
    REQUIRE(completed_output > 0);
    REQUIRE(lzfse_decoder_lzfse(lzvn_block, 300, dst.data(), completed_output, &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_ERROR);
    REQUIRE(lzfse_decoder_lzfse(lzvn_block, 1000, dst.data(), 2999, &src_used, &dst_used, &symbols) ==
            LZFSE_DECODER_DST_FULL);
    delete image;
}

TEST_CASE("lzfse_decoder_symbols", "[support]") {
    std::vector<uint8_t> dst(65536);
    size_t src_used = 0;
    size_t dst_used = 0;
    uint64_t symbols = 0;
    auto decode = [&](const std::vector<uint8_t> &src, size_t dst_size) {
        return lzfse_decoder_lzfse(src.data(), src.size(), dst.data(), dst_size, &src_used, &dst_used, &symbols);
    };
    /* raw_stream.lzfse: 196 literals and 146 matches, which decode to 5000 bytes */
    auto *image = map_file("decmpfs_apfs.raw");
    const std::vector<uint8_t> stream(image->get_buf() + 573440, image->get_buf() + 573440 + 387);
    delete image;
    REQUIRE(decode(stream, 5000) == LZFSE_DECODER_OK);
    REQUIRE(symbols == 196 + 146);

    /* Blocks of 40000 literals and no matches write nothing: one with an uncompressed header and two with a
     * compressed one */
    auto blocks = lzfse_block(40000, 0, 0, std::vector<uint8_t>(8, 0));
    const std::vector<uint8_t> bvx2 = {'b', 'v', 'x', '2', 0, 0, 0, 0, 0x40, 0x9C, 0, 0, 0, 0, 0, 0x70, 0, 0, 0, 0,
                                       0, 8, 0, 0x70, 32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    REQUIRE(decode(bvx2, 35000) == LZFSE_DECODER_ERROR); // no preceding table to reuse
    blocks.insert(blocks.end(), bvx2.begin(), bvx2.end());
    blocks.insert(blocks.end(), bvx2.begin(), bvx2.end());
    /* A stream can have two symbols per byte of output space, and 50000 more. With one byte less the third
     * block is not decoded. */
    REQUIRE(decode(blocks, 35000) == LZFSE_DECODER_SRC_EMPTY);
    REQUIRE(symbols == 120000);
    REQUIRE(src_used == 780 + 40 + 40);
    REQUIRE(dst_used == 0);
    REQUIRE(decode(blocks, 34999) == LZFSE_DECODER_DST_FULL);
    REQUIRE(symbols == 80000);
    REQUIRE(src_used == 780 + 40);
    REQUIRE(dst_used == 0);
    /* Output that was already written does not take from that: a stored block of 35000 bytes comes first here */
    std::vector<uint8_t> full = {'b', 'v', 'x', '-', 0xB8, 0x88, 0, 0};
    full.resize(8 + 35000);
    full.insert(full.end(), blocks.begin(), blocks.end());
    REQUIRE(decode(full, 35000) == LZFSE_DECODER_SRC_EMPTY);
    REQUIRE(symbols == 120000);
    REQUIRE(dst_used == 35000);

    // A table-less first block stops at the literal lookup after charging its symbols.
    auto no_tables = bvx2;
    no_tables[13] = 1;
    REQUIRE(decode(no_tables, 5000) == LZFSE_DECODER_ERROR);
    REQUIRE(symbols == 40001);
    REQUIRE(src_used == 32);

    // Establish a distance table in the first block. The second supplies its
    // own literal, L and M tables; its missing D table must not use the old one.
    const std::vector<uint8_t> payload(8, 0);
    const auto good = lzfse_block(28, 1, 18, payload);
    auto pair = good;
    pair.insert(pair.end(), good.begin(), good.end());
    REQUIRE(decode(pair, 5000) == LZFSE_DECODER_SRC_EMPTY);
    REQUIRE(dst_used == 56);
    const auto missing_distance = lzfse_block(28, 1, 18, payload, false);
    pair.resize(good.size());
    pair.insert(pair.end(), missing_distance.begin(), missing_distance.end());
    REQUIRE(decode(pair, 5000) == LZFSE_DECODER_ERROR);
    REQUIRE(symbols == 2 * (28 + 1));
    REQUIRE(dst_used == 28);
    // An excessive literal count fails header validation before it is charged.
    REQUIRE(decode(lzfse_block(40004, 0, 0, std::vector<uint8_t>(8, 0)), 5000) == LZFSE_DECODER_ERROR);
    REQUIRE(symbols == 0);

    /* Empty matches write nothing either. They need output to refer to, so the first block writes 28 literals. */
    blocks = lzfse_block(28, 1, 18, std::vector<uint8_t>(8, 0));
    const auto matches = lzfse_block(0, 10000, 0, std::vector<uint8_t>(8, 0));
    blocks.insert(blocks.end(), matches.begin(), matches.end());
    /* and 10000 more in a compressed header (without tables of its own, this block uses the last one's) */
    auto bvx2_matches = bvx2;
    bvx2_matches[8] = bvx2_matches[9] = 0;
    bvx2_matches[13] = 0x10;
    bvx2_matches[14] = 0x27;
    blocks.insert(blocks.end(), bvx2_matches.begin(), bvx2_matches.end());
    REQUIRE(decode(blocks, 5000) == LZFSE_DECODER_SRC_EMPTY);
    REQUIRE(symbols == 28 + 1 + 10000 + 10000);
    REQUIRE(dst_used == 28);
}

TEST_CASE("lzfse_decoder_block", "[support]") {
    auto *image = map_file("decmpfs_apfs.raw");
    std::vector<uint8_t> dst(8192);
    size_t src_used = 0;
    size_t dst_used = 0;
    uint64_t symbols = 0;
    uint64_t size = 0;

    /* Walking the blocks of raw_stream.lzfse (bvx2) and t11_lzfse.txt's attribute data (bvxn)
     * ends where the decoder ends */
    for (const auto &[pos, kind] : std::vector<std::pair<size_t, int>>{{573440, LZFSE_DECODER_BLOCK_LZFSE},
                                                                         {487440, LZFSE_DECODER_BLOCK_LZVN}}) {
        const uint8_t *stream = image->get_buf() + pos;
        REQUIRE(lzfse_decoder_lzfse(stream, 1000, dst.data(), dst.size(), &src_used, &dst_used, &symbols) ==
                LZFSE_DECODER_OK);
        size_t walked = 0;
        while (lzfse_decoder_block(stream + walked, 1000 - walked, &size) != LZFSE_DECODER_BLOCK_END) {
            REQUIRE(lzfse_decoder_block(stream + walked, 1000 - walked, &size) == kind);
            walked += size;
        }
        REQUIRE(size == 4);
        REQUIRE(walked + 4 == src_used);
    }
    /* A header cut off by the end of the input: the fixed part of a bvx2 header is 32 bytes */
    REQUIRE(lzfse_decoder_block(image->get_buf() + 573440, 31, &size) == LZFSE_DECODER_BLOCK_NONE);
    REQUIRE(size == 0);
    delete image;

    const std::vector<uint8_t> stored = {'b', 'v', 'x', '-', 0xff, 0xff, 0xff, 0xff};
    REQUIRE(lzfse_decoder_block(stored.data(), stored.size(), &size) == LZFSE_DECODER_BLOCK_STORED);
    REQUIRE(size == 8 + 0xffffffffull);
    REQUIRE(lzfse_decoder_block(stored.data(), stored.size() - 1, &size) == LZFSE_DECODER_BLOCK_NONE);
    const std::vector<uint8_t> lzvn = {'b', 'v', 'x', 'n', 0xff, 0xff, 0xff, 0xff, 5, 0, 0, 0};
    REQUIRE(lzfse_decoder_block(lzvn.data(), lzvn.size(), &size) == LZFSE_DECODER_BLOCK_LZVN);
    REQUIRE(size == 12 + 5);
    REQUIRE(lzfse_decoder_block(lzvn.data(), lzvn.size() - 1, &size) == LZFSE_DECODER_BLOCK_NONE);
    const std::vector<uint8_t> end = {'b', 'v', 'x', '$'};
    REQUIRE(lzfse_decoder_block(end.data(), end.size(), &size) == LZFSE_DECODER_BLOCK_END);
    REQUIRE(lzfse_decoder_block(end.data(), end.size() - 1, &size) == LZFSE_DECODER_BLOCK_NONE);
    const std::vector<uint8_t> unknown = {'b', 'v', 'x', 'Z', 0, 0, 0, 0};
    REQUIRE(lzfse_decoder_block(unknown.data(), unknown.size(), &size) == LZFSE_DECODER_BLOCK_NONE);
}

struct decmpfs_file {
    std::string path;
    std::string data;
    std::string sha1;
};
using decmpfs_ranges_t = std::vector<std::pair<size_t, size_t>>;

static std::vector<decmpfs_file> decmpfs_decode(const sbuf_t &sbuf, decmpfs_ranges_t *used = nullptr)
{
    std::vector<decmpfs_file> files;
    decmpfs_decode_page(sbuf, [&files](sbuf_t *decoded) {
        files.push_back({decoded->pos0.str(), decoded->asString(), decoded->hash()});
        delete decoded;
    }, used);
    return files;
}

/* Decode bytes as if they were at pos in an image */
static std::vector<decmpfs_file> decmpfs_decode(const std::vector<uint8_t> &bytes, size_t pos,
                                                decmpfs_ranges_t *used = nullptr)
{
    const sbuf_t sbuf(pos0_t() + pos, bytes.data(), bytes.size());
    return decmpfs_decode(sbuf, used);
}

static std::vector<uint8_t> image_bytes(const sbuf_t &image, size_t pos, size_t len)
{
    return std::vector<uint8_t>(image.get_buf() + pos, image.get_buf() + pos + len);
}

static void put_le(std::vector<uint8_t> &bytes, size_t pos, uint64_t value, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        bytes[pos + i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

TEST_CASE("decmpfs_decode_page", "[scanners]") {
    struct expected_file {
        std::string path;
        size_t size;
        std::string sha1;
    };
    struct image_t {
        std::string fname;
        std::vector<expected_file> files;   // in order of position
        std::pair<size_t, size_t> slack_file_range; // t08_slack.txt: its table and LZVN data, without the slack
        std::vector<size_t> file_streams;   // LZFSE streams that are part of files of type 11 and 12
        std::vector<size_t> other_streams;  // the LZFSE streams in t08_slack.txt's slack and raw_stream.lzfse
    };
    const std::vector<image_t> images {
        {"decmpfs_apfs.raw",
         {{"380928-DECMPFS-0", 3000, "099eb71e5d1b36d84368cc436052cdce4d4b1fa9"},   // t07_lzvn.txt
          {"389120-DECMPFS-0", 600, "aee56cd4d74339b139427f4fb57a5cbb0e8fc81c"},    // t07_stored.txt
          {"393216-DECMPFS-0", 150000, "fce6800305e2846447aba98b67309bc00d7c60b9"}, // t08_lzvn.txt
          {"413696-DECMPFS-0", 67536, "fb1d923f11b34e6f146c9b92270d53c7c2375f19"},  // t08_stored.bin
          {"483328-DECMPFS-0", 20000, "ded174dac6442e45d26797c1c18dc60c5fbbc46b"},  // t08_slack.txt
          {"487424-DECMPFS-0", 3000, "a4a5d778d4a8eba7e4b2ad17bf2b63d443023e35"},   // t11_lzfse.txt
          {"491520-DECMPFS-0", 600, "8f9fb1af041c8227f78c4700beb56e496ad351a0"},    // t11_stored.txt
          {"495616-DECMPFS-0", 150000, "44062b3bf9e4d707afb2768f6836bcfeacd33d86"}, // t12_lzfse.txt
          {"503808-DECMPFS-0", 67536, "3ed90ee018e05bdf6b1c149ac597dc1db8f327c2"}}, // t12_stored.bin
         {483328, 485734},
         {487440, 495632, 497796, 499949, 569357},
         {485734, 573440}},
        {"decmpfs_hfs.raw",
         {{"49230-DECMPFS-0", 3000, "099eb71e5d1b36d84368cc436052cdce4d4b1fa9"},    // t07_lzvn.txt
          {"49726-DECMPFS-0", 600, "aee56cd4d74339b139427f4fb57a5cbb0e8fc81c"},     // t07_stored.txt
          {"50648-DECMPFS-0", 3000, "a4a5d778d4a8eba7e4b2ad17bf2b63d443023e35"},    // t11_lzfse.txt
          {"51160-DECMPFS-0", 600, "8f9fb1af041c8227f78c4700beb56e496ad351a0"},     // t11_stored.txt
          {"139264-DECMPFS-0", 67536, "fb1d923f11b34e6f146c9b92270d53c7c2375f19"},  // t08_stored.bin
          {"208896-DECMPFS-0", 20000, "ded174dac6442e45d26797c1c18dc60c5fbbc46b"},  // t08_slack.txt
          {"212992-DECMPFS-0", 150000, "44062b3bf9e4d707afb2768f6836bcfeacd33d86"}, // t12_lzfse.txt
          {"221184-DECMPFS-0", 67536, "3ed90ee018e05bdf6b1c149ac597dc1db8f327c2"},  // t12_stored.bin
          {"466944-DECMPFS-0", 150000, "fce6800305e2846447aba98b67309bc00d7c60b9"}},// t08_lzvn.txt
         {208896, 211302},
         {50664, 213008, 215172, 217325, 286733},
         {211302, 290816}},
    };
    for (const auto &image : images) {
        auto *sbufp = map_file(image.fname);
        const sbuf_t sbuf(pos0_t(), sbufp->get_buf(), sbufp->bufsize); // paths without the file name
        decmpfs_ranges_t used;
        const auto files = decmpfs_decode(sbuf, &used);
        REQUIRE(files.size() == image.files.size());
        for (size_t i = 0; i < files.size(); i++) {
            REQUIRE(files[i].path == image.files[i].path);
            REQUIRE(files[i].data.size() == image.files[i].size);
            REQUIRE(files[i].sha1 == image.files[i].sha1);
        }

        /* The ranges that were decoded leave out the slack after an LZVN stream */
        const auto in_used = [&used](size_t pos) {
            return std::any_of(used.begin(), used.end(), [pos](const auto &r) { return r.first <= pos && pos < r.second; });
        };
        REQUIRE(std::find(used.begin(), used.end(), image.slack_file_range) != used.end());
        for (const auto pos : image.file_streams) {
            REQUIRE(in_used(pos));
        }
        for (const auto pos : image.other_streams) {
            REQUIRE(!in_used(pos));
        }
        delete sbufp;
    }
}

TEST_CASE("lzfse-falls-back-after-decmpfs-handoff-failure", "[scanners]") {
    struct failing_handoff : scanner_params {
        using scanner_params::scanner_params;
        mutable std::vector<std::string> received {};
        void recurse(const sbuf_t *child) const override {
            std::unique_ptr<const sbuf_t> owned(child);
            const auto path = child->pos0.str();
            if (path == "495616-DECMPFS-0") throw std::bad_alloc();
            received.push_back(path);
        }
    };
    scanner_config sc;
    scanner_set ss(sc, feature_recorder_set::flags_disabled(), nullptr);
    ss.add_scanner(scan_decmpfs);
    ss.add_scanner(scan_lzfse);
    ss.apply_scanner_commands();
    std::unique_ptr<sbuf_t> image(map_file("decmpfs_apfs.raw"));
    sbuf_t page(pos0_t(), image->get_buf(), image->bufsize);
    failing_handoff sp(sc, &ss, nullptr, scanner_params::PHASE_SCAN, &page);
    REQUIRE_THROWS_AS(scan_lzfse(sp), std::bad_alloc);
    const auto received = [&sp](const char *path) {
        return std::find(sp.received.begin(), sp.received.end(), path) != sp.received.end();
    };
    REQUIRE(received("487424-DECMPFS-0"));         // earlier successful delivery
    REQUIRE_FALSE(received("487440-LZFSE-0"));     // its embedded stream was skipped
    REQUIRE(received("503808-DECMPFS-0"));         // later fork was still submitted as a file
    REQUIRE(received("495632-LZFSE-0"));           // first chunk of the undelivered fork
    REQUIRE(received("573440-LZFSE-0"));           // later standalone stream
}

TEST_CASE("scan_decmpfs", "[scanners]") {
    const std::vector<std::pair<std::string, std::vector<std::string>>> images {
        {"decmpfs_apfs.raw",
         {"380928-DECMPFS-1000\ttype7.lzvn@example.com",
          "389120-DECMPFS-200\ttype7.stored@example.com",
          "393216-DECMPFS-65524\tchunk.boundary@example.com",
          "393216-DECMPFS-140000\ttype8.lzvn@example.com",
          "413696-DECMPFS-66036\ttype8.stored@example.com",
          "483328-DECMPFS-9000\ttype8.slack@example.com",
          "485734-LZFSE-1000\tin.the.slack@example.com",
          "487424-DECMPFS-1000\ttype11.lzfse@example.com",
          "491520-DECMPFS-200\ttype11.stored@example.com",
          "495616-DECMPFS-10000\ttype12.chunk0@example.com",
          "495616-DECMPFS-80000\ttype12.chunk1@example.com",
          "495616-DECMPFS-140000\ttype12.chunk2@example.com",
          "503808-DECMPFS-66036\ttype12.stored@example.com",
          "573440-LZFSE-2500\traw.stream@example.com"}},
        {"decmpfs_hfs.raw",
         {"49230-DECMPFS-1000\ttype7.lzvn@example.com",
          "49726-DECMPFS-200\ttype7.stored@example.com",
          "50648-DECMPFS-1000\ttype11.lzfse@example.com",
          "51160-DECMPFS-200\ttype11.stored@example.com",
          "139264-DECMPFS-66036\ttype8.stored@example.com",
          "208896-DECMPFS-9000\ttype8.slack@example.com",
          "211302-LZFSE-1000\tin.the.slack@example.com",
          "212992-DECMPFS-10000\ttype12.chunk0@example.com",
          "212992-DECMPFS-80000\ttype12.chunk1@example.com",
          "212992-DECMPFS-140000\ttype12.chunk2@example.com",
          "221184-DECMPFS-66036\ttype12.stored@example.com",
          "290816-LZFSE-2500\traw.stream@example.com",
          "466944-DECMPFS-65524\tchunk.boundary@example.com",
          "466944-DECMPFS-140000\ttype8.lzvn@example.com"}},
    };
    for (const auto &[fname, features] : images) {
        auto outdir = test_scanners({scan_email, scan_decmpfs, scan_lzfse}, map_file(fname));
        auto email_txt = getLines(outdir / "email.txt");
        for (const auto &feature : features) {
            REQUIRE(requireFeature(email_txt, feature));
        }
        /* The streams of files of type 11 and 12 are only decoded as part of the files */
        REQUIRE(std::count_if(email_txt.begin(), email_txt.end(),
                              [](const std::string &line) { return has(line, "-LZFSE-"); }) == 2);
    }
}

TEST_CASE("scan_lzfse_without_decmpfs", "[scanners]") {
    auto outdir = test_scanners({scan_email, scan_lzfse}, map_file("decmpfs_apfs.raw"));
    auto email_txt = getLines(outdir / "email.txt");
    for (const auto &feature : {"485734-LZFSE-1000\tin.the.slack@example.com",
                                "487440-LZFSE-1000\ttype11.lzfse@example.com",
                                "495632-LZFSE-10000\ttype12.chunk0@example.com",
                                "497796-LZFSE-14464\ttype12.chunk1@example.com",
                                "499949-LZFSE-8928\ttype12.chunk2@example.com",
                                "569357-LZFSE-500\ttype12.stored@example.com",
                                "573440-LZFSE-2500\traw.stream@example.com"}) {
        REQUIRE(requireFeature(email_txt, feature));
    }
    REQUIRE(std::count_if(email_txt.begin(), email_txt.end(),
                          [](const std::string &line) { return has(line, "-LZFSE-"); }) == 7);
    REQUIRE(std::count_if(email_txt.begin(), email_txt.end(),
                          [](const std::string &line) { return has(line, "-DECMPFS-"); }) == 0);
}

TEST_CASE("scan_lzfse_stream_of_blocks", "[scanners]") {
    /* A stream of two stored blocks. Its second block is decoded as part of it, not as a stream of its own. */
    std::vector<uint8_t> stream;
    for (const std::string data : {" first@example.com ", " second@example.com "}) {
        const std::string magic = "bvx-";
        stream.insert(stream.end(), magic.begin(), magic.end());
        stream.resize(stream.size() + 4);
        put_le(stream, stream.size() - 4, data.size(), 4);
        stream.insert(stream.end(), data.begin(), data.end());
    }
    const std::string end = "bvx$";
    stream.insert(stream.end(), end.begin(), end.end());

    auto outdir = test_scanners({scan_email, scan_lzfse}, new sbuf_t(pos0_t(), stream.data(), stream.size()));
    auto email_txt = getLines(outdir / "email.txt");
    REQUIRE(requireFeature(email_txt, "0-LZFSE-1\tfirst@example.com"));
    REQUIRE(requireFeature(email_txt, "0-LZFSE-20\tsecond@example.com"));
    REQUIRE(std::count_if(email_txt.begin(), email_txt.end(),
                          [](const std::string &line) { return has(line, "-LZFSE-"); }) == 2);
}

TEST_CASE("scan_lzfse_cut_off_stream", "[scanners]") {
    /* A stream must end in the buffer (see scan_lzfse.cpp). t11_lzfse.txt's attribute data is an LZFSE
     * stream of one LZVN block. Cut after 300 bytes it is not decoded, though the 1969 bytes that decode
     * before the cut hold its email address. */
    auto *image = map_file("decmpfs_apfs.raw");
    const auto cut = image_bytes(*image, 487440, 300);
    delete image;
    auto outdir = test_scanners({scan_email, scan_lzfse}, new sbuf_t(pos0_t(), cut.data(), cut.size()));
    auto email_txt = getLines(outdir / "email.txt");
    REQUIRE(std::count_if(email_txt.begin(), email_txt.end(),
                          [](const std::string &line) { return has(line, "-LZFSE-"); }) == 0);
}

/* Streams that do not decode (see scan_lzfse.cpp). raw_stream.lzfse is 387 bytes of LZFSE that decode to
 * 5000, with an address at 2500. */
static std::vector<uint8_t> raw_stream()
{
    auto *image = map_file("decmpfs_apfs.raw");
    const auto stream = image_bytes(*image, 573440, 387);
    delete image;
    return stream;
}

/* A stored block's header: "bvx-" and the size of its data */
static void append_stored_header(std::vector<uint8_t> &bytes, uint32_t size)
{
    bytes.insert(bytes.end(), {'b', 'v', 'x', '-', 0, 0, 0, 0});
    put_le(bytes, bytes.size() - 4, size, 4);
}

static std::vector<std::string> scan_lzfse_email(const std::vector<uint8_t> &bytes)
{
    auto outdir = test_scanners({scan_email, scan_lzfse}, new sbuf_t(pos0_t(), bytes.data(), bytes.size()));
    return getLines(outdir / "email.txt");
}

static long count_lzfse(const std::vector<std::string> &email_txt)
{
    return std::count_if(email_txt.begin(), email_txt.end(),
                         [](const std::string &line) { return has(line, "-LZFSE-"); });
}

TEST_CASE("scan_lzfse_stream_size", "[scanners]") {
    /* A stream is first decoded into 64 KiB, and again into more if that is not enough. Each of these is one
     * stored block with an address at its end, and raw_stream.lzfse right after it. */
    const std::string address = " end.of.stream@example.com ";
    for (const size_t size : {1000, 65535, 65536, 65537, 200000}) {
        std::vector<uint8_t> bytes;
        append_stored_header(bytes, size);
        bytes.insert(bytes.end(), size - address.size(), '.');
        bytes.insert(bytes.end(), address.begin(), address.end());
        bytes.insert(bytes.end(), {'b', 'v', 'x', '$'});
        const std::string next = std::to_string(bytes.size());
        const auto stream = raw_stream();
        bytes.insert(bytes.end(), stream.begin(), stream.end());
        auto email_txt = scan_lzfse_email(bytes);
        REQUIRE(requireFeature(email_txt, "0-LZFSE-" + std::to_string(size - address.size() + 1) +
                                              "\tend.of.stream@example.com"));
        REQUIRE(requireFeature(email_txt, next + "-LZFSE-2500\traw.stream@example.com"));
        REQUIRE(count_lzfse(email_txt) == 2);
    }

    /* The bytes of a stream that decodes are not searched for more streams. This stored block ends with
     * raw_stream.lzfse without its end marker, and that stream would decode with the one after the block. */
    std::vector<uint8_t> bytes;
    const auto stream = raw_stream();
    append_stored_header(bytes, 70000 + 383);
    bytes.insert(bytes.end(), 70000, '.');
    bytes.insert(bytes.end(), stream.begin(), stream.begin() + 383);
    bytes.insert(bytes.end(), {'b', 'v', 'x', '$'});
    REQUIRE(count_lzfse(scan_lzfse_email(bytes)) == 0);
}

TEST_CASE("scan_lzfse_useless_stored_block", "[scanners]") {
    /* "bvx-" with a size that runs past the end of the buffer cannot decode, so it is not tried. Each of
     * these 1000 would otherwise read to the end of the buffer, and the stream after them would be
     * missed once those reads used up the budget. The size is far below lzfse_max_uncompr_size, which is
     * the other reason not to try a stored block. */
    std::vector<uint8_t> bytes;
    for (size_t k = 0; k < 1000; k++) {
        append_stored_header(bytes, 0x10000);
    }
    const auto stream = raw_stream();
    bytes.insert(bytes.end(), stream.begin(), stream.end());
    auto email_txt = scan_lzfse_email(bytes);
    REQUIRE(requireFeature(email_txt, "8000-LZFSE-2500\traw.stream@example.com"));
    REQUIRE(count_lzfse(email_txt) == 1);
}

TEST_CASE("scan_lzfse_failed_stream_blocks", "[scanners]") {
    /* 20 stored blocks, each holding a stream of one stored block, and then bytes that are not a block:
     * the chain does not decode, and each stream in it is found on its own. The later blocks are not
     * decoded as streams of their own, since each would read on to the same end. Otherwise those reads
     * would use up the budget, and the streams in the last 16 blocks would be missed. Each stream holds
     * its own address, since the scanner set skips a decoded buffer that it has seen before. */
    std::vector<uint8_t> bytes;
    std::vector<std::string> features;
    for (size_t k = 0; k < 20; k++) {
        const std::string data = " stream" + std::to_string(10 + k) + "@example.com ";
        append_stored_header(bytes, 8 + data.size() + 4);
        features.push_back(std::to_string(bytes.size()) + "-LZFSE-1\t" + data.substr(1, data.size() - 2));
        append_stored_header(bytes, data.size());
        bytes.insert(bytes.end(), data.begin(), data.end());
        bytes.insert(bytes.end(), {'b', 'v', 'x', '$'});
    }
    bytes.insert(bytes.end(), {'j', 'u', 'n', 'k'});
    auto email_txt = scan_lzfse_email(bytes);
    for (const auto &feature : features) {
        REQUIRE(requireFeature(email_txt, feature));
    }
    REQUIRE(count_lzfse(email_txt) == 20);
}

TEST_CASE("scan_lzfse_stream_after_failed_lzvn_block", "[scanners]") {
    /* An LZVN block of 10 bytes whose 11 bytes of data hold only 2 literals and the end of stream does
     * not decode, and the decoder stops at the end of the block. It never reads the stream that starts
     * there, so that stream is still tried. */
    std::vector<uint8_t> bytes = {'b', 'v', 'x', 'n', 10, 0, 0, 0, 11, 0, 0, 0,
                                  0xE2, 'a', 'b', 0x06, 0, 0, 0, 0, 0, 0, 0};
    const auto stream = raw_stream();
    bytes.insert(bytes.end(), stream.begin(), stream.end());
    auto email_txt = scan_lzfse_email(bytes);
    REQUIRE(requireFeature(email_txt, "23-LZFSE-2500\traw.stream@example.com"));
    REQUIRE(count_lzfse(email_txt) == 1);
}

TEST_CASE("scan_lzfse_failed_read_budget", "[scanners]") {
    /* 64 stored blocks that start 8 bytes apart and all end at bytes that are not a block, so none
     * decodes. Together they read more than four times the buffer, and after that the scan goes on from
     * where each stream that does not decode stopped. So raw_stream.lzfse stored in a block that does
     * not decode is missed, and the one after that block is found. */
    std::vector<uint8_t> bytes;
    const size_t JUNK = 64 * 8;
    for (size_t k = 0; k < 64; k++) {
        append_stored_header(bytes, JUNK - 8 * k - 8);
    }
    bytes.insert(bytes.end(), {'j', 'u', 'n', 'k'});
    const auto stream = raw_stream();
    append_stored_header(bytes, stream.size());
    bytes.insert(bytes.end(), stream.begin(), stream.end());
    bytes.insert(bytes.end(), {'j', 'u', 'n', 'k'});
    bytes.insert(bytes.end(), stream.begin(), stream.end());
    auto email_txt = scan_lzfse_email(bytes);
    REQUIRE(requireFeature(email_txt, std::to_string(JUNK + 4 + 395 + 4) + "-LZFSE-2500\traw.stream@example.com"));
    REQUIRE(count_lzfse(email_txt) == 1);
}

TEST_CASE("decmpfs_damaged_forks", "[scanners]") {
    auto *image = map_file("decmpfs_apfs.raw");
    /* t08_lzvn.txt: a fork of 17462 bytes with chunks at 16, 7572 and 15152 that decode to 150000 bytes */
    const size_t FORK = 393216;
    const auto fork = image_bytes(*image, FORK, 17462);
    const auto whole = decmpfs_decode(fork, FORK);
    REQUIRE(whole.size() == 1);
    REQUIRE(whole[0].sha1 == "fce6800305e2846447aba98b67309bc00d7c60b9");

    /* A fork cut off by the end of the buffer decodes up to the last whole chunk, and not at all
     * if its first chunk is cut off */
    for (const auto &[cut, size] : std::vector<std::pair<size_t, size_t>>{
             {17461, 131072}, {15152 + 100, 131072}, {15152, 131072}, {7572 + 100, 65536}, {7572, 65536}}) {
        const auto files = decmpfs_decode(std::vector<uint8_t>(fork.begin(), fork.begin() + cut), FORK);
        REQUIRE(files.size() == 1);
        REQUIRE(files[0].path == "393216-DECMPFS-0");
        REQUIRE(files[0].data == whole[0].data.substr(0, size));
    }
    REQUIRE(decmpfs_decode(std::vector<uint8_t>(fork.begin(), fork.begin() + 7571), FORK).empty());

    /* A chunk that does not decode to 64 KiB ends the file: here the second chunk starts with the third */
    {
        auto bad = fork;
        std::copy(fork.begin() + 15152, fork.end(), bad.begin() + 7572);
        decmpfs_ranges_t used;
        const auto files = decmpfs_decode(bad, FORK, &used);
        REQUIRE(files.size() == 1);
        REQUIRE(files[0].data == whole[0].data.substr(0, 65536));
        REQUIRE(used == decmpfs_ranges_t{{0, 7572}});
    }

    /* The offsets must increase */
    {
        auto bad = fork;
        put_le(bad, 8, 7572, 4);        // the second chunk is empty
        REQUIRE(decmpfs_decode(bad, FORK).empty());
    }

    /* The table is a whole number of offsets: here two bytes follow it, and each offset is 2 more */
    {
        auto bad = fork;
        bad.insert(bad.begin() + 16, {0, 0});
        const uint32_t offsets[] {16, 7572, 15152, 17462};
        for (size_t k = 0; k < 4; k++) {
            put_le(bad, 4 * k, offsets[k] + 2, 4);
        }
        REQUIRE(decmpfs_decode(bad, FORK).empty());
    }

    /* A chunk may be up to 66560 bytes long */
    {
        auto big = fork;
        big.resize(15152 + 66561);
        put_le(big, 12, 15152 + 66560, 4);
        const auto files = decmpfs_decode(big, FORK);
        REQUIRE(files.size() == 1);
        REQUIRE(files[0].data == whole[0].data);
        put_le(big, 12, 15152 + 66561, 4);
        REQUIRE(decmpfs_decode(big, FORK).empty());
    }

    /* A stored chunk is all of its bytes after the first, and the last chunk may hold up to 64 KiB.
     * t08_stored.bin: a fork with a stored chunk at 12 and an LZVN chunk at 65549 */
    {
        auto stored = image_bytes(*image, 413696, 65549); // the table and the stored chunk
        stored.push_back(0x06);
        stored.insert(stored.end(), 65536, 'x');
        put_le(stored, 8, stored.size(), 4);
        auto files = decmpfs_decode(stored, 413696);
        REQUIRE(files.size() == 1);
        REQUIRE(files[0].data.size() == 131072);
        REQUIRE(files[0].data.substr(65536) == std::string(65536, 'x'));
        stored.push_back('x');
        put_le(stored, 8, stored.size(), 4);
        files = decmpfs_decode(stored, 413696);
        REQUIRE(files.size() == 1);
        REQUIRE(files[0].data.size() == 65536);
    }

    /* A fork with one chunk must decode to more bytes than the chunk takes */
    const auto one_chunk = [](const std::vector<uint8_t> &chunk) {
        std::vector<uint8_t> bytes(8 + chunk.size());
        put_le(bytes, 0, 8, 4);
        put_le(bytes, 4, 8 + chunk.size(), 4);
        std::copy(chunk.begin(), chunk.end(), bytes.begin() + 8);
        return bytes;
    };
    const auto lzvn = image_bytes(*image, 380928 + 16, 416); // t07_lzvn.txt's data: 416 bytes that decode to 3000
    const auto files = decmpfs_decode(one_chunk(lzvn), 0);
    REQUIRE(files.size() == 1);
    REQUIRE(files[0].sha1 == "099eb71e5d1b36d84368cc436052cdce4d4b1fa9");
    std::vector<uint8_t> stored {0x06};
    stored.insert(stored.end(), 100, 'x');
    REQUIRE(decmpfs_decode(one_chunk(stored), 0).empty());
    std::vector<uint8_t> literal {0xe0, 100 - 16}; // LZVN: 100 literal bytes, then the end of the stream
    literal.insert(literal.end(), 100, 'x');
    literal.insert(literal.end(), {0x06, 0, 0, 0, 0, 0, 0, 0});
    REQUIRE(decmpfs_decode(one_chunk(literal), 0).empty());

    /* Runs of increasing 32-bit numbers look like a table at each of their positions */
    for (const uint32_t step : {4u, 1024u}) {
        std::vector<uint8_t> run(1024 * 1024);
        for (size_t i = 0; i < run.size(); i += 4) {
            put_le(run, i, i / 4 * step, 4);
        }
        REQUIRE(decmpfs_decode(run, 0).empty());
    }
    delete image;
}

TEST_CASE("decmpfs_slack_between_chunks", "[scanners]") {
    /* t12_lzfse.txt's fork, with raw_stream.lzfse after the end of its second chunk. The stream is
     * not part of the file, so scan_lzfse decodes it, and only it. */
    auto *image = map_file("decmpfs_apfs.raw");
    auto fork = image_bytes(*image, 495616, 5180); // chunks at 16, 2180 and 4333
    const auto stream = image_bytes(*image, 573440, 387);
    fork.insert(fork.begin() + 4333, stream.begin(), stream.end());
    put_le(fork, 8, 4333 + 387, 4);
    put_le(fork, 12, 5180 + 387, 4);
    decmpfs_ranges_t used;
    const auto files = decmpfs_decode(fork, 0, &used);
    REQUIRE(files.size() == 1);
    REQUIRE(files[0].sha1 == "44062b3bf9e4d707afb2768f6836bcfeacd33d86");
    REQUIRE(used == decmpfs_ranges_t{{0, 4333}, {4333 + 387, 5180 + 387}});

    auto outdir = test_scanners({scan_email, scan_decmpfs, scan_lzfse}, new sbuf_t(pos0_t(), fork.data(), fork.size()));
    auto email_txt = getLines(outdir / "email.txt");
    REQUIRE(requireFeature(email_txt, "4333-LZFSE-2500\traw.stream@example.com"));
    REQUIRE(std::count_if(email_txt.begin(), email_txt.end(),
                          [](const std::string &line) { return has(line, "-LZFSE-"); }) == 1);
    delete image;
}

TEST_CASE("decmpfs_file_in_a_file", "[scanners]") {
    /* A compressed file inside the data of another is decoded from that file's decoded data, and not
     * again where it lies. Here t07_lzvn.txt's attribute is in t08_stored.bin's stored chunk, at 1000
     * in the decoded file. */
    auto *image = map_file("decmpfs_apfs.raw");
    auto fork = image_bytes(*image, 413696, 65849);
    const auto attr = image_bytes(*image, 380928, 16 + 416);
    std::copy(attr.begin(), attr.end(), fork.begin() + 13 + 1000);
    auto outdir = test_scanners({scan_email, scan_decmpfs}, new sbuf_t(pos0_t(), fork.data(), fork.size()));
    auto email_txt = getLines(outdir / "email.txt");
    REQUIRE(requireFeature(email_txt, "0-DECMPFS-1000-DECMPFS-1000\ttype7.lzvn@example.com"));
    REQUIRE(std::count_if(email_txt.begin(), email_txt.end(), [](const std::string &line) {
                return has(line, "-DECMPFS-1000\ttype7.lzvn@example.com");
            }) == 1);
    delete image;
}

TEST_CASE("decmpfs_and_lzfse_page_boundary", "[scanners]") {
    /* Things are decoded in the page where they start, and the margin after the page only completes them */
    auto *image = map_file("decmpfs_apfs.raw");
    const auto image_sbuf = [&image](size_t pos, size_t len, size_t pagesize) {
        auto *sbuf = sbuf_t::sbuf_malloc(pos0_t() + pos, len, pagesize);
        memcpy(sbuf->malloc_buf(), image->get_buf() + pos, len);
        return sbuf;
    };
    /* t07_lzvn.txt's attribute at 380928 and t07_stored.txt's at 389120 */
    for (const auto &[pagesize, nfiles] : std::vector<std::pair<size_t, size_t>>{{8192, 1}, {8193, 2}}) {
        auto *sbuf = image_sbuf(380928, 12288, pagesize);
        const auto files = decmpfs_decode(*sbuf);
        REQUIRE(files.size() == nfiles);
        REQUIRE(files.back().sha1 == (nfiles == 1 ? "099eb71e5d1b36d84368cc436052cdce4d4b1fa9"
                                                  : "aee56cd4d74339b139427f4fb57a5cbb0e8fc81c"));
        delete sbuf;
    }
    /* raw_stream.lzfse at 573440 */
    for (const auto &[pagesize, nstreams] : std::vector<std::pair<size_t, long>>{{100, 0}, {101, 1}}) {
        auto outdir = test_scanners({scan_email, scan_lzfse}, image_sbuf(573440 - 100, 1100, pagesize));
        auto email_txt = getLines(outdir / "email.txt");
        REQUIRE(std::count_if(email_txt.begin(), email_txt.end(), [](const std::string &line) {
                    return has(line, "573440-LZFSE-2500\traw.stream@example.com");
                }) == nstreams);
    }
    delete image;
}

TEST_CASE("decmpfs_and_lzfse_next_page", "[scanners]") {
    /* scan_lzfse leaves alone the streams that scan_decmpfs decodes in the same page only. A type-12 fork
     * that runs on into the next page is decoded whole from the page of its table, and the chunks that
     * start in a later page are decoded again there, where the table is out of view. So is the inline
     * data of a type-11 attribute whose header is in the last 16 bytes of a page. Their addresses are
     * reported twice. */
    auto *image = map_file("decmpfs_apfs.raw");
    const auto pages = [&image](size_t start, size_t end, size_t pagesize) {
        /* scan the pages from start to end, each with the rest of the bytes as its margin */
        std::vector<std::string> email_txt;
        for (size_t pos = start; pos < end; pos += pagesize) {
            auto *sbuf = sbuf_t::sbuf_malloc(pos0_t() + pos, end - pos, std::min(pagesize, end - pos));
            memcpy(sbuf->malloc_buf(), image->get_buf() + pos, end - pos);
            auto outdir = test_scanners({scan_email, scan_decmpfs, scan_lzfse}, sbuf);
            const auto lines = getLines(outdir / "email.txt");
            email_txt.insert(email_txt.end(), lines.begin(), lines.end());
        }
        return email_txt;
    };
    const auto count = [](const std::vector<std::string> &email_txt, const std::string &text) {
        return std::count_if(email_txt.begin(), email_txt.end(),
                             [&text](const std::string &line) { return has(line, text); });
    };
    /* t12_lzfse.txt's fork at 495616 has chunks at 495632, 497796 and 499949 */
    auto email_txt = pages(495616, 503808, 2000);
    REQUIRE(count(email_txt, "type12.chunk0@example.com") == 1);
    for (const auto &feature : {"495616-DECMPFS-80000\ttype12.chunk1@example.com",
                                "497796-LZFSE-14464\ttype12.chunk1@example.com",
                                "495616-DECMPFS-140000\ttype12.chunk2@example.com",
                                "499949-LZFSE-8928\ttype12.chunk2@example.com"}) {
        REQUIRE(requireFeature(email_txt, feature));
    }
    REQUIRE(count(email_txt, "type12.chunk1@example.com") == 2);
    REQUIRE(count(email_txt, "type12.chunk2@example.com") == 2);
    /* t11_lzfse.txt's attribute at 487424, 8 bytes before the end of a page. Its LZVN data holds the
     * address uncompressed, so scan_email also reports it at 487604, which is not counted here. */
    email_txt = pages(487424 + 8 - 2000, 491520, 2000);
    REQUIRE(requireFeature(email_txt, "487424-DECMPFS-1000\ttype11.lzfse@example.com"));
    REQUIRE(requireFeature(email_txt, "487440-LZFSE-1000\ttype11.lzfse@example.com"));
    REQUIRE(count(email_txt, "-1000\ttype11.lzfse@example.com") == 2);
    delete image;
}

TEST_CASE("decmpfs_damaged_attributes", "[scanners]") {
    auto *image = map_file("decmpfs_apfs.raw");
    /* t07_lzvn.txt: a header and 416 bytes of LZVN that decode to 3000 bytes */
    const size_t ATTR = 380928;
    const auto attr = image_bytes(*image, ATTR, 16 + 416);
    const auto files = decmpfs_decode(attr, ATTR);
    REQUIRE(files.size() == 1);
    REQUIRE(files[0].path == "380928-DECMPFS-0");
    REQUIRE(files[0].sha1 == "099eb71e5d1b36d84368cc436052cdce4d4b1fa9");

    /* The data must decode to the size in the header */
    for (const uint64_t size : {2999u, 3001u}) {
        auto bad = attr;
        put_le(bad, 8, size, 8);
        REQUIRE(decmpfs_decode(bad, ATTR).empty());
    }
    /* An attribute that is cut off is not decoded */
    REQUIRE(decmpfs_decode(std::vector<uint8_t>(attr.begin(), attr.end() - 1), ATTR).empty());
    /* Nor one whose first match is at the previous distance (see lzfse_decoder) */
    auto no_distance = image_bytes(*image, ATTR, 16);
    no_distance.insert(no_distance.end(), {0xF0, 0x00, 0x06, 0, 0, 0, 0, 0, 0, 0});
    put_le(no_distance, 8, 16, 8);
    REQUIRE(decmpfs_decode(no_distance, ATTR).empty());
    /* t07_stored.txt: a header, then 0x06 and the 600 bytes of the file */
    const size_t STORED = 389120;
    const auto stored = image_bytes(*image, STORED, 16 + 1 + 600);
    const auto stored_files = decmpfs_decode(stored, STORED);
    REQUIRE(stored_files.size() == 1);
    REQUIRE(stored_files[0].sha1 == "aee56cd4d74339b139427f4fb57a5cbb0e8fc81c");
    REQUIRE(decmpfs_decode(std::vector<uint8_t>(stored.begin(), stored.end() - 1), STORED).empty());
    /* The data is in the attribute, which holds at most 3802 bytes: 16 of header, 0x06 and 3785 of the file */
    for (const auto &[size, nfiles] : std::vector<std::pair<size_t, size_t>>{{3785, 1}, {3786, 0}}) {
        auto big = image_bytes(*image, STORED, 16 + 1);
        big.insert(big.end(), size, 'x');
        put_le(big, 8, size, 8);
        REQUIRE(decmpfs_decode(big, STORED).size() == nfiles);
    }

    /* Inline data larger than 64 KiB, and of exactly that size: a space, matches that repeat it, 3 bytes and
     * then 271 at a time, and the rest as text. As LZVN, and as an LZFSE stream of one LZVN block. */
    const auto inline_data = [](uint32_t type, size_t size, uint64_t size_in_header) {
        const std::string address = "large.inline@example.c";
        const size_t matches = (size - 4 - address.size()) / 271;
        const std::string text = std::string(size - 4 - address.size() - matches * 271, '.') + address;
        std::vector<uint8_t> data {0x40, 0x01, ' '};
        for (size_t k = 0; k < matches; k++) {
            data.insert(data.end(), {0xF0, 0xFF});
        }
        data.insert(data.end(), {0xE0, static_cast<uint8_t>(text.size() - 16)});
        data.insert(data.end(), text.begin(), text.end());
        data.insert(data.end(), {0x06, 0, 0, 0, 0, 0, 0, 0});
        std::vector<uint8_t> bytes {'f', 'p', 'm', 'c'};
        bytes.resize(16);
        put_le(bytes, 4, type, 4);
        put_le(bytes, 8, size_in_header, 8);
        if (type == 11) {
            bytes.insert(bytes.end(), {'b', 'v', 'x', 'n', 0, 0, 0, 0, 0, 0, 0, 0});
            put_le(bytes, 20, size, 4);
            put_le(bytes, 24, data.size(), 4);
            data.insert(data.end(), {'b', 'v', 'x', '$'});
        }
        bytes.insert(bytes.end(), data.begin(), data.end());
        return std::make_pair(bytes, std::string(4 + matches * 271, ' ') + text);
    };
    for (const uint32_t type : {7u, 11u}) {
        for (const size_t size : {65536, 65537, 100000}) {
            const auto [bytes, data] = inline_data(type, size, size);
            decmpfs_ranges_t used;
            const auto large_files = decmpfs_decode(bytes, 0, &used);
            REQUIRE(large_files.size() == 1);
            REQUIRE(large_files[0].data == data);
            REQUIRE(used == decmpfs_ranges_t{{0, bytes.size()}});
            /* The data must decode to the size in the header here too */
            for (const uint64_t bad_size : {size - 1, size + 1, size_t(200000)}) {
                REQUIRE(decmpfs_decode(inline_data(type, size, bad_size).first, 0).empty());
            }
        }
    }

    /* t11_lzfse.txt: a header and LZFSE data. Of the types that would decode it, only 11 does:
     * type 12 keeps its data in the resource fork, and type 3 is zlib, which is not decoded */
    const size_t ATTR11 = 487424;
    const auto attr11 = image_bytes(*image, ATTR11, 4096);
    REQUIRE(decmpfs_decode(attr11, ATTR11).size() == 1);
    for (const uint32_t type : {3u, 12u}) {
        auto bad = attr11;
        put_le(bad, 4, type, 4);
        REQUIRE(decmpfs_decode(bad, ATTR11).empty());
    }
    delete image;
}

TEST_CASE("scan_email16", "[scanners]") {
    /* utf-16 tests */
    {
        uint8_t c[] {"h\000t\000t\000p\000:\000/\000/\000w\000w\000w\000.\000h\000h\000s\000.\000g\000o\000v\000/\000o\000"
                "c\000r\000/\000h\000i\000p\000a\000a\000/\000c\000o\000n\000s\000u\000m\000"
                "e\000r\000_\000r\000i\000g\000h\000t\000s\000.\000p\000d\000f\000"};
        auto *sbufp = new sbuf_t(pos0_t(), c, sizeof(c));
        auto outdir = test_scanner(scan_email, sbufp);
        auto url_txt = getLines( outdir / "url.txt" );
        REQUIRE( requireFeature(url_txt,"0\thttp://www.hhs.gov/ocr/hipaa/consumer_rights.pdf\t"));
        auto url_histogram_txt = getLines( outdir / "url_histogram.txt" );
        REQUIRE( requireFeature(url_histogram_txt,"n=1\thttp://www.hhs.gov/ocr/hipaa/consumer_rights.pdf\t(utf16=1)"));
    }
}

TEST_CASE("scan_utmp_big_endian", "[scanners]") {
    auto outdir = test_scanner(scan_utmp, map_file("wtmp-sparc-be"));
    const auto carved = getLines(outdir / "utmp_carved.txt");
    REQUIRE( std::count_if(carved.begin(), carved.end(), [](const std::string &line) {
        return line.find("\tutmp_carved/") != std::string::npos;
    }) == 100 );
}


TEST_CASE("scan_email_excludes_html_quote_entity", "[scanners]") {
    const auto has_url_feature = [](const std::vector<std::string> &lines, const std::string &feature) {
        for (const auto &line : lines) {
            if (has(line, "\t" + feature + "\t")) return true;
        }
        return false;
    };

    auto *sbufp = new sbuf_t("http://www.icra.org/ratingsv02.html&quot;");
    auto outdir = test_scanner(scan_email, sbufp);
    auto url_txt = getLines(outdir / "url.txt");
    REQUIRE( requireFeature(url_txt, "0\thttp://www.icra.org/ratingsv02.html\t") );
    REQUIRE_FALSE( has_url_feature(url_txt, "http://www.icra.org/ratingsv02.html&quot;") );

    auto *host_sbufp = new sbuf_t("http://www.msn.com&quot;");
    auto host_outdir = test_scanner(scan_email, host_sbufp);
    auto host_url_txt = getLines(host_outdir / "url.txt");
    REQUIRE( requireFeature(host_url_txt, "0\thttp://www.msn.com\t") );
    REQUIRE_FALSE( has_url_feature(host_url_txt, "http://www.msn.com&quot;") );
}

TEST_CASE("scan_exif0", "[scanners]") {
    auto *sbufp = map_file("1.jpg");
    REQUIRE( sbufp->bufsize == 7323 );
    auto res = jpeg_validator::validate_jpeg(*sbufp);
    REQUIRE( res.how == jpeg_validator::COMPLETE );
    delete sbufp;
}

TEST_CASE("scan_exif1", "[scanners]") {
    auto *sbufp = map_file("exif_demo1.jpg");
    auto outdir = test_scanner(scan_exif, sbufp); // deletes sbufp
    auto exif_txt = getLines( outdir / "exif.txt" );
    auto last     = getLast(exif_txt);
    REQUIRE( has(last, "<ifd0.tiff.Make>Apple</ifd0.tiff.Make>"));
    REQUIRE( has(last, "<ifd0.tiff.Model>iPhone SE (2nd generation)</ifd0.tiff.Model>"));
    REQUIRE( has(last, "<ifd0.tiff.Orientation>1</ifd0.tiff.Orientation>" ));
    REQUIRE( has(last, "<ifd0.tiff.XResolution>72/1</ifd0.tiff.XResolution>" ));
    REQUIRE( has(last, "<ifd0.tiff.YResolution>72/1</ifd0.tiff.YResolution>" ));
    REQUIRE( has(last, "<ifd0.tiff.ResolutionUnit>2</ifd0.tiff.ResolutionUnit>" ));
    REQUIRE( has(last, "<ifd0.tiff.Software>15.2</ifd0.tiff.Software>" ));
    REQUIRE( has(last, "<ifd0.tiff.DateTime>2021:12:19 12:04:36</ifd0.tiff.DateTime>" ));
    REQUIRE( has(last, "<ifd0.tiff.YCbCrPositioning>1</ifd0.tiff.YCbCrPositioning>" ));
    REQUIRE( has(last, "<ifd0.exif.ExposureTime>1/1000</ifd0.exif.ExposureTime>" ));
    REQUIRE( has(last, "<ifd0.exif.FNumber>9/5</ifd0.exif.FNumber>" ));
    REQUIRE( has(last, "<ifd0.exif.ExposureProgram>2</ifd0.exif.ExposureProgram>" ));
    REQUIRE( has(last, "<ifd0.exif.PhotographicSensitivity>20</ifd0.exif.PhotographicSensitivity>" ));
    REQUIRE( has(last, "<ifd0.exif.ExifVersion>0232</ifd0.exif.ExifVersion>" ));
    REQUIRE( has(last, "<ifd0.exif.DateTimeOriginal>2021:12:19 12:04:36</ifd0.exif.DateTimeOriginal>" ));
    REQUIRE( has(last, "<ifd0.exif.DateTimeDigitized>2021:12:19 12:04:36</ifd0.exif.DateTimeDigitized>" ));
    REQUIRE( has(last, "<ifd0.exif.ComponentsConfiguration>\\001\\002\\003%00</ifd0.exif.ComponentsConfiguration>" ));
    REQUIRE( has(last, "<ifd0.exif.ShutterSpeedValue>70777/7102</ifd0.exif.ShutterSpeedValue>" ));
    REQUIRE( has(last, "<ifd0.exif.ApertureValue>54823/32325</ifd0.exif.ApertureValue>" ));
    REQUIRE( has(last, "<ifd0.exif.BrightnessValue>38857/4398</ifd0.exif.BrightnessValue>" ));
    REQUIRE( has(last, "<ifd0.exif.ExposureBiasValue>0/1</ifd0.exif.ExposureBiasValue>" ));
    REQUIRE( has(last, "<ifd0.exif.MeteringMode>5</ifd0.exif.MeteringMode>" ));
    REQUIRE( has(last, "<ifd0.exif.Flash>16</ifd0.exif.Flash>" ));
    REQUIRE( has(last, "<ifd0.exif.FocalLength>399/100</ifd0.exif.FocalLength>" ));
    REQUIRE( has(last, "<ifd0.exif.SubjectArea>ߝקࢩԲ</ifd0.exif.SubjectArea>" ));
    REQUIRE( has(last, "<ifd0.exif.SubSecTime>912</ifd0.exif.SubSecTime>" ));
    REQUIRE( has(last, "<ifd0.exif.SubSecTimeOriginal>912</ifd0.exif.SubSecTimeOriginal>" ));
    REQUIRE( has(last, "<ifd0.exif.SubSecTimeDigitized>912</ifd0.exif.SubSecTimeDigitized>" ));
    REQUIRE( has(last, "<ifd0.exif.FlashpixVersion>0100</ifd0.exif.FlashpixVersion>" ));
    REQUIRE( has(last, "<ifd0.exif.ColorSpace>65535</ifd0.exif.ColorSpace>" ));
    REQUIRE( has(last, "<ifd0.exif.PixelXDimension>4032</ifd0.exif.PixelXDimension>" ));
    REQUIRE( has(last, "<ifd0.exif.PixelYDimension>3024</ifd0.exif.PixelYDimension>" ));
    REQUIRE( has(last, "<ifd0.exif.SensingMethod>2</ifd0.exif.SensingMethod>" ));
    REQUIRE( has(last, "<ifd0.exif.SceneType>1</ifd0.exif.SceneType>" ));
    REQUIRE( has(last, "<ifd0.exif.ExposureMode>0</ifd0.exif.ExposureMode>" ));
    REQUIRE( has(last, "<ifd0.exif.WhiteBalance>0</ifd0.exif.WhiteBalance>" ));
    REQUIRE( has(last, "<ifd0.exif.FocalLengthIn35mmFilm>28</ifd0.exif.FocalLengthIn35mmFilm>" ));
    REQUIRE( has(last, "<ifd0.exif.SceneCaptureType>0</ifd0.exif.SceneCaptureType>" ));
    REQUIRE( has(last, "<ifd0.exif.LensSpecification>4183519/1048501 4183519/1048501 9/5 9/5</ifd0.exif.LensSpecification>" ));
    REQUIRE( has(last, "<ifd0.exif.LensMake>Apple</ifd0.exif.LensMake>" ));
    REQUIRE( has(last, "<ifd0.exif.LensModel>iPhone SE (2nd generation) back camera 3.99mm f/1.8</ifd0.exif.LensModel>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSLatitudeRef>N</ifd0.gps.GPSLatitudeRef>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSLatitude>41/1 28/1 58/100</ifd0.gps.GPSLatitude>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSLongitudeRef>W</ifd0.gps.GPSLongitudeRef>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSLongitude>70/1 37/1 2168/100</ifd0.gps.GPSLongitude>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSAltitudeRef>0</ifd0.gps.GPSAltitudeRef>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSAltitude>11909/2217</ifd0.gps.GPSAltitude>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSSpeedRef>K</ifd0.gps.GPSSpeedRef>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSSpeed>18195/40397</ifd0.gps.GPSSpeed>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSImgDirectionRef>T</ifd0.gps.GPSImgDirectionRef>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSImgDirection>211471/740</ifd0.gps.GPSImgDirection>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSDestBearingRef>T</ifd0.gps.GPSDestBearingRef>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSDestBearing>211471/740</ifd0.gps.GPSDestBearing>" ));
    REQUIRE( has(last, "<ifd0.gps.GPSHPositioningError>36467/969</ifd0.gps.GPSHPositioningError>" ));
}

#ifdef HAVE_EXIV2
TEST_CASE("scan_exiv2", "[scanners]") {
    auto* sbufp = map_file("exif_demo1.jpg");
    auto outdir = test_scanner(scan_exiv2, sbufp);
    const auto exiv2_txt = getLines(outdir / "exiv2.txt");
    REQUIRE(has(getLast(exiv2_txt), "<Exif.Image.Make>Apple</Exif.Image.Make>"));
}
#endif

// exif_demo2.tiff from https://github.com/ianare/exif-samples.git
TEST_CASE("scan_exif2", "[scanners]") {
    auto *sbufp = map_file("exif_demo2.tiff");
    auto outdir = test_scanner(scan_exif, sbufp); // deletes sbufp
    auto exif_txt = getLines( outdir / "exif.txt" );
    auto last     = getLast(exif_txt);
    REQUIRE( has(last, "<ifd0.tiff.ImageWidth>199</ifd0.tiff.ImageWidth>"));
    REQUIRE( has(last, "<ifd0.tiff.Compression>5</ifd0.tiff.Compression>"));
    REQUIRE( has(last, "<ifd0.tiff.PhotometricInterpreation>2</ifd0.tiff.PhotometricInterpreation>"));
    REQUIRE( has(last, "<ifd0.tiff.StripOffsets>8</ifd0.tiff.StripOffsets>"));
    REQUIRE( has(last, "<ifd0.tiff.Orientation>1</ifd0.tiff.Orientation>"));
    REQUIRE( has(last, "<ifd0.tiff.SamplesPerPixel>4</ifd0.tiff.SamplesPerPixel>"));
    REQUIRE( has(last, "<ifd0.tiff.RowsPerStrip>47</ifd0.tiff.RowsPerStrip>"));
    REQUIRE( has(last, "<ifd0.tiff.StripByteCounts>6205</ifd0.tiff.StripByteCounts>"));
    REQUIRE( has(last, "<ifd0.tiff.XResolution>1207959552/16777216</ifd0.tiff.XResolution>"));
    REQUIRE( has(last, "<ifd0.tiff.YResolution>1207959552/16777216</ifd0.tiff.YResolution>"));
    REQUIRE( has(last, "<ifd0.tiff.PlanarConfiguration>1</ifd0.tiff.PlanarConfiguration>"));
    REQUIRE( has(last, "<ifd0.tiff.ResolutionUnit>2</ifd0.tiff.ResolutionUnit>"));
    REQUIRE( has(last, "<ifd0.tiff.Software>Mac OS X 10.5.8 (9L31a)</ifd0.tiff.Software>"));
    REQUIRE( has(last, "<ifd0.tiff.DateTime>2012:01:09 22:52:11</ifd0.tiff.DateTime>"));
    REQUIRE( has(last, "<ifd0.tiff.Artist>Jean Cornillon</ifd0.tiff.Artist>"));
}


// exif_demo2.tiff from https://github.com/ianare/exif-samples.git
TEST_CASE("scan_exif3", "[scanners]") {
    auto *sbufp = map_file("exif_demo3.psd");
    auto outdir = test_scanner(scan_exif, sbufp); // deletes sbufp
    auto exif_txt = getLines( outdir / "exif.txt" );
    auto last     = getLast(exif_txt);

    REQUIRE( has(last, "<ifd0.tiff.Orientation>1</ifd0.tiff.Orientation>"));
    REQUIRE( has(last, "<ifd0.tiff.XResolution>3000000/10000</ifd0.tiff.XResolution>"));
    REQUIRE( has(last, "<ifd0.tiff.YResolution>3000000/10000</ifd0.tiff.YResolution>"));
    REQUIRE( has(last, "<ifd0.tiff.ResolutionUnit>2</ifd0.tiff.ResolutionUnit>"));
    REQUIRE( has(last, "<ifd0.tiff.Software>Adobe Photoshop 23.1 (Macintosh)</ifd0.tiff.Software>"));
    REQUIRE( has(last, "<ifd0.tiff.DateTime>2021:12:19 17:32:57</ifd0.tiff.DateTime>"));
    REQUIRE( has(last, "<ifd0.exif.ColorSpace>1</ifd0.exif.ColorSpace>"));
    REQUIRE( has(last, "<ifd0.exif.PixelXDimension>300</ifd0.exif.PixelXDimension>"));
    REQUIRE( has(last, "<ifd0.exif.PixelYDimension>300</ifd0.exif.PixelYDimension>"));
    REQUIRE( has(last, "<ifd1.tiff.Compression>6</ifd1.tiff.Compression>"));
    REQUIRE( has(last, "<ifd1.tiff.XResolution>72/1</ifd1.tiff.XResolution>"));
    REQUIRE( has(last, "<ifd1.tiff.YResolution>72/1</ifd1.tiff.YResolution>"));
    REQUIRE( has(last, "<ifd1.tiff.ResolutionUnit>2</ifd1.tiff.ResolutionUnit>"));
    REQUIRE( has(last, "<ifd1.tiff.JPEGInterchangeFormat>306</ifd1.tiff.JPEGInterchangeFormat>"));
    REQUIRE( has(last, "<ifd1.tiff.JPEGInterchangeFormatLength>0</ifd1.tiff.JPEGInterchangeFormatLength>"));
    REQUIRE( has(last, "<ifd0.tiff.Orientation>1</ifd0.tiff.Orientation>"));
    REQUIRE( has(last, "<ifd0.tiff.XResolution>3000000/10000</ifd0.tiff.XResolution>"));
    REQUIRE( has(last, "<ifd0.tiff.YResolution>3000000/10000</ifd0.tiff.YResolution>"));
    REQUIRE( has(last, "<ifd0.tiff.ResolutionUnit>2</ifd0.tiff.ResolutionUnit>"));
    REQUIRE( has(last, "<ifd0.tiff.Software>Adobe Photoshop 23.1 (Macintosh)</ifd0.tiff.Software>"));
    REQUIRE( has(last, "<ifd0.tiff.DateTime>2021:12:19 17:32:57</ifd0.tiff.DateTime>"));
    REQUIRE( has(last, "<ifd0.exif.ColorSpace>1</ifd0.exif.ColorSpace>"));
    REQUIRE( has(last, "<ifd0.exif.PixelXDimension>300</ifd0.exif.PixelXDimension>"));
    REQUIRE( has(last, "<ifd0.exif.PixelYDimension>300</ifd0.exif.PixelYDimension>"));
    REQUIRE( has(last, "<ifd1.tiff.Compression>6</ifd1.tiff.Compression>"));
    REQUIRE( has(last, "<ifd1.tiff.XResolution>72/1</ifd1.tiff.XResolution>"));
    REQUIRE( has(last, "<ifd1.tiff.YResolution>72/1</ifd1.tiff.YResolution>"));
    REQUIRE( has(last, "<ifd1.tiff.ResolutionUnit>2</ifd1.tiff.ResolutionUnit>"));
    REQUIRE( has(last, "<ifd1.tiff.JPEGInterchangeFormat>306</ifd1.tiff.JPEGInterchangeFormat>"));
    REQUIRE( has(last, "<ifd1.tiff.JPEGInterchangeFormatLength>0</ifd1.tiff.JPEGInterchangeFormatLength>"));
}


TEST_CASE("scan_msxml","[scanners]") {
    auto *sbufp = map_file("KML_Samples.kml");
    std::string bufstr = msxml_extract_text(*sbufp);
    REQUIRE( bufstr.find("http://maps.google.com/mapfiles/kml/pal3/icon19.png") != std::string::npos);
    REQUIRE( bufstr.find("A collection showing how easy it is to create 3-dimensional") != std::string::npos);
    delete sbufp;
}

TEST_CASE("scan_sqlite_carve_length", "[scanners]") {
    constexpr size_t prefix_size = 64;
    constexpr size_t page_size = 512;
    constexpr size_t trailer_size = 64;
    std::string data(prefix_size + page_size + trailer_size, '\x7f');
    data.replace(prefix_size, 16, std::string("SQLite format 3\0", 16));
    data[prefix_size + 16] = 0x02; // 512-byte page size, big-endian
    data[prefix_size + 17] = 0x00;
    data[prefix_size + 28] = 0x00; // one database page, big-endian
    data[prefix_size + 29] = 0x00;
    data[prefix_size + 30] = 0x00;
    data[prefix_size + 31] = 0x01;

    auto outdir = test_scanner(scan_sqlite, sbuf_t::sbuf_malloc(pos0_t(), data));
    std::vector<std::filesystem::path> carved_files;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(outdir / "sqlite_carved")) {
        if (entry.is_regular_file()) {
            carved_files.push_back(entry.path());
        }
    }
    REQUIRE(carved_files.size() == 1);
    REQUIRE(std::filesystem::file_size(carved_files.front()) == page_size);
}

TEST_CASE("scan_msxml_empty_text", "[scanners]") {
    const auto initial_sbuf_count = sbuf_t::sbuf_count.load();
    test_scanner(scan_msxml, sbuf_t::sbuf_malloc(pos0_t(), "<?xml version='1.0'?><document/>"));
    REQUIRE(sbuf_t::sbuf_count == initial_sbuf_count);
}

TEST_CASE("scan_json1", "[scanners]") {
    /* Make a scanner set with a single scanner and a single command to enable all the scanners.
     */
    auto *sbufp = new sbuf_t("hello {\"hello\": 10, \"world\": 20, \"another\": 30, \"language\": 40} world");
    auto outdir = test_scanner(scan_json, sbufp); // deletes sbufp

    /* Read the output */
    auto json_txt = getLines( outdir / "json.txt" );
    auto last = getLast(json_txt);

    REQUIRE(last.size() > 40);
    REQUIRE(last.substr( last.size() - 40) == "6ee8c369e2f111caa9610afc99d7fae877e616c9");
    REQUIRE(true);
}



/****************************************************************
 ** Network test cases
 */

/*
 * First packet of a wget from http://www.google.com/ over ipv4:

 # ifconfig en0
 en0: flags=8863<UP,BROADCAST,SMART,RUNNING,SIMPLEX,MULTICAST> mtu 1500
 options=400<CHANNEL_IO>
 ether 2c:f0:a2:f3:a8:ee
 inet6 fe80::1896:319a:43fa:a6fe%en0 prefixlen 64 secured scopeid 0x4
 inet 172.20.0.185 netmask 0xfffff000 broadcast 172.20.15.255
 nd6 options=201<PERFORMNUD,DAD>
 media: autoselect
 status: active
 # tcpdump -r packet1.pcap -vvvv -x
 reading from file packet1.pcap, link-type EN10MB (Ethernet)
 08:39:26.039111 IP (tos 0x0, ttl 64, id 0, offset 0, flags [DF], proto TCP (6), length 64)
 172.20.0.185.59910 > lax30s03-in-f4.1e100.net.http: Flags [SEW], cksum 0x8efd (correct), seq 2878109014, win 65535, options [mss 1460,nop,wscale 6,nop,nop,TS val 1914841783 ecr 0,sackOK,eol], length 0
 0x0000:  4500 0040 0000 4000 4006 3b8d ac14 00b9
 0x0010:  acd9 a584 ea06 0050 ab8c 7556 0000 0000
 0x0020:  b0c2 ffff 8efd 0000 0204 05b4 0103 0306
 0x0030:  0101 080a 7222 2ab7 0000 0000 0402 0000
 bash-3.2# xxd packet1.pcap
 00000000: d4c3 b2a1 0200 0400 0000 0000 0000 0000  ................
 00000010: 0000 0400 0100 0000 fe7e 0e61 c798 0000  .........~.a....
 00000020: 4e00 0000 4e00 0000 0050 e804 774b 2cf0  N...N....P..wK,.
 00000030: a2f3 a8ee 0800 4500 0040 0000 4000 4006  ......E..@..@.@.
 00000040: 3b8d ac14 00b9 acd9 a584 ea06 0050 ab8c  ;............P..
 00000050: 7556 0000 0000 b0c2 ffff 8efd 0000 0204  uV..............
 00000060: 05b4 0103 0306 0101 080a 7222 2ab7 0000  ..........r"*...
 00000070: 0000 0402 0000                           ......
*/

/* ethernet frame for packet above. Note that it starts 6 bytes before the source ethernet mac address.
 * validated with packet decoder at https://hpd.gasmi.net/.
 172.20.0.185 → 172.217.165.132 TCP 59910 → 80 [SYN, ECN, CWR]
 Ethernet II
 Destination: Nomadix_04:77:4b (00:50:e8:04:77:4b)
 Source: Apple_f3:a8:ee (2c:f0:a2:f3:a8:ee)
 Type: IPv4 (0x0800)
 Internet Protocol Version 4
 0100 .... = Version: 4
 .... 0101 = Header Length: 20 bytes (5)
 Differentiated Services Field: 0x00 (DSCP: CS0, ECN: Not-ECT)
 Total Length: 64
 Identification: 0x0000 (0)
 Flags: 0x40, Don't fragment
 Fragment Offset: 0
 Time to Live: 64
 Protocol: TCP (6)
 Header Checksum: 0x3b8d   (15245)
 Header checksum status: Unverified
 Source Address: 172.20.0.185
 Destination Address: 172.217.165.132
 Transmission Control Protocol
 Source Port: 59910
 Destination Port: 80
 Stream index: 0
 TCP Segment Len: 0
 Sequence Number: 0
 Sequence Number (raw): 2878109014
 Next Sequence Number: 1
 Acknowledgment Number: 0
 Acknowledgment number (raw): 0
 1011 .... = Header Length: 44 bytes (11)
 Flags: 0x0c2 (SYN, ECN, CWR)
 Window: 65535
 Calculated window size: 65535
 Checksum: 0x8efd
 Checksum Status: Unverified
 Urgent Pointer: 0
 Options: (24 bytes), Maximum segment size, No-Operation (NOP), Window scale, No-Operation (NOP), No-Operation (NOP), Timestamps, SACK permitted, End of Option List (EOL)
 Timestamps

*/
const uint8_t packet1[] = {
    0x00, 0x50, 0xe8, 0x04, // ethernet header
    0x77, 0x4b, 0x2c, 0xf0,
    0xa2, 0xf3, 0xa8, 0xee,
    0x08, 0x00,
    0x45, 0x00, 0x00, 0x40, // ipv4 header
    0x00, 0x00, 0x40, 0x00, 0x40, 0x06,
    0x3b, 0x8d, 0xac, 0x14,
    0x00, 0xb9, 0xac, 0xd9,
    0xa5, 0x84, 0xea, 0x06, 0x00, 0x50, 0xab, 0x8c,
    0x75, 0x56, 0x00, 0x00, 0x00, 0x00, 0xb0, 0xc2, 0xff, 0xff, 0x8e, 0xfd, 0x00, 0x00, 0x02, 0x04,
    0x05, 0xb4, 0x01, 0x03, 0x03, 0x06, 0x01, 0x01, 0x08, 0x0a, 0x72, 0x22, 0x2a, 0xb7, 0x00, 0x00,
    0x00, 0x00, 0x04, 0x02, 0x00, 0x00
};

const uint16_t addr1[] = { 0x2603, 0x3003, 0x0127, 0x1000, 0x9440, 0x31dd, 0xdd50, 0xe403 };
const uint16_t addr2[] = { 0xffff, 0xffff, 0xffff, 0xffff, 0x6eee, 0xe608, 0x1111, 0x1187 };


/****************************************************************/
/*

    Internet Protocol Version 6
        0110 .... = Version: 6
        .... 0000 0000 .... .... .... .... .... = Traffic Class: 0x00 (DSCP: CS0, ECN: Not-ECT)
            .... 0000 00.. .... .... .... .... .... = Differentiated Services Codepoint: Default (0)
            .... .... ..00 .... .... .... .... .... = Explicit Congestion Notification: Not ECN-Capable Transport (0)
        .... .... .... 0000 0000 0000 0000 0000 = Flow Label: 0x00000
        Payload Length: 36
        Next Header: UDP (17)
        Hop Limit: 1
        Source Address: fe80::c46b:e4:d55:62b1
        Destination Address: ff02::1:3
    User Datagram Protocol
        Source Port: 63902
        Destination Port: 5355
        Length: 36
        Checksum: 0x21dc
        Checksum Status: Unverified
        Stream index: 0
        Timestamps
            Time since first frame: 0.000000000 seconds
            Time since previous frame: 0.000000000 seconds
        UDP payload (28 bytes)
    Link-local Multicast Name Resolution (query)
        Transaction ID: 0x7e2a
        Flags: 0x0000 Standard query
            0... .... .... .... = Response: Message is a query
            .000 0... .... .... = Opcode: Standard query (0)
            .... .0.. .... .... = Conflict: None
            .... ..0. .... .... = Truncated: Message is not truncated
            .... ...0 .... .... = Tentative: Not tentative
        Questions: 1
        Answer RRs: 0
        Authority RRs: 0
        Additional RRs: 0
        Queries
            xzignbnfvi: type A, class IN
                Name: xzignbnfvi
                Name Length: 10
                Label Count: 1
                Type: A (Host Address) (1)
                Class: IN (0x0001)
*/


TEST_CASE("scan_net1", "[scanners]") {
    /* We did a rather involved rewrite of scan_net for BE2 so we want to check all of the methods with the
     * data a few bytes into the sbuf.
     */
    constexpr size_t frame_offset = 15;           // where we put the packet. Make sure that it is not byte-aligned!
    constexpr size_t ETHERNET_FRAME_SIZE = 14;
    uint8_t buf[1024];
    memset(buf,0xee,sizeof(buf));       // arbitrary data
    memcpy(buf + frame_offset, packet1, sizeof(packet1)); // copy it to an offset that is not byte-aligned
    sbuf_t sbuf(pos0_t(), buf, sizeof(buf));

    constexpr size_t packet1_ip_len = sizeof(packet1) - ETHERNET_FRAME_SIZE; // 14 bytes for ethernet header

    REQUIRE( packet1_ip_len == 64); // from above

    /* Make an sbuf with just the packet, for initial testing */
    sbuf_t sbufip = sbuf.slice(frame_offset + ETHERNET_FRAME_SIZE);

    scan_net_t::generic_iphdr_t h {} ;

    REQUIRE( scan_net_t::sanityCheckIP46Header( sbufip, 0 , &h, nullptr) == true );
    REQUIRE( h.checksum_valid == true );

    /* Now try with the offset */
    REQUIRE( scan_net_t::sanityCheckIP46Header( sbuf, frame_offset + ETHERNET_FRAME_SIZE, &h, nullptr) == true );
    REQUIRE( h.is_4() == true);
    REQUIRE( h.is_6() == false);
    REQUIRE( h.is_4or6() == true);
    REQUIRE( h.checksum_valid == true );

    /* Change the IP address and make sure that the header is valid but the checksum is not */
    buf[frame_offset + ETHERNET_FRAME_SIZE + 14]++; // increment destination address
    REQUIRE( scan_net_t::sanityCheckIP46Header( sbufip, 0 , &h, nullptr) == true );
    REQUIRE( h.checksum_valid == false );

    /* Break the port and make sure that the header is no longer valid */
    buf[frame_offset + ETHERNET_FRAME_SIZE] += 0x10; // increment header length
    REQUIRE( scan_net_t::sanityCheckIP46Header( sbufip, 0 , &h, nullptr) == false );

    /* Try some IP addresses to make sure they check or do not check */
    REQUIRE( sizeof(addr1) == 16 );
    REQUIRE( sizeof(addr2) == 16 );

    /* Put the addresses into network order and check */
    uint16_t addr[8];
    for (int i=0;i<8;i++){
      addr[i] = htons(addr1[i]);
    }
    REQUIRE( scan_net_t::invalidIP6(addr) == false );

    for (int i=0;i<8;i++){
      addr[i] = htons(addr2[i]);
    }
    REQUIRE( scan_net_t::invalidIP6(addr) == true );
}

TEST_CASE("ipv6_checksum_captured_packets", "[scanners]") {
    constexpr size_t pcap_file_header_size = 24;
    constexpr size_t pcap_record_header_size = 16;
    constexpr size_t ethernet_header_size = 14;
    constexpr uint8_t next_headers[] = {IPPROTO_TCP, IPPROTO_UDP, IPPROTO_ICMPV6};

    std::unique_ptr<sbuf_t> pcap(map_file("ipv6_checksum_paths.pcap"));
    size_t record = pcap_file_header_size;
    for (const uint8_t next_header : next_headers) {
        const size_t captured_length = pcap->get32u(record + 8);
        const size_t frame = record + pcap_record_header_size;
        REQUIRE(pcap->get16uBE(frame + 12) == ETHERTYPE_IPV6);
        const sbuf_t ip6 = pcap->slice(frame + ethernet_header_size, captured_length - ethernet_header_size);
        scan_net_t::generic_iphdr_t h {};

        REQUIRE(ip6.get8u(6) == next_header);
        REQUIRE(scan_net_t::ip6_cksum_valid(ip6, 0));
        REQUIRE(scan_net_t::sanityCheckIP46Header(ip6, 0, &h, nullptr));
        REQUIRE(h.is_6());
        REQUIRE(h.checksum_valid);
        record = frame + captured_length;
    }
    REQUIRE(record == pcap->bufsize);
}

TEST_CASE("scan_net_ipv6_carve", "[scanners]")
{
    const auto outdir = test_scanner(scan_net, map_file("ipv6_checksum_paths.pcap"));

    const auto ip = getLines(outdir / "ip.txt");
    REQUIRE(requireFeature(ip, "3ffe:507:0:1:200:86ff:fe05:80da"));
    REQUIRE(requireFeature(ip, "3ffe:501:4819::42"));
    REQUIRE(requireFeature(ip, "fe80::260:97ff:fe07:69ea"));
    REQUIRE(std::filesystem::file_size(outdir / "packets.pcap") > pcap_writer::TCPDUMP_HEADER_SIZE);
}

TEST_CASE("scan_pdf", "[scanners]") {
    auto *sbufp = map_file("pdf_words2.pdf");
    pdf_extractor pe(*sbufp);
    pe.find_streams();
    REQUIRE( pe.streams.size() == 4 );
    REQUIRE( pe.streams[1].stream_start == 2214);
    REQUIRE( pe.streams[1].endstream_tag == 4827);
    pe.decompress_streams_extract_text();
    REQUIRE( pe.texts.size() == 1 );
    REQUIRE( pe.texts[0].txt.substr(0,30) == "-rw-r--r--    1 simsong  staff");
    delete sbufp;
}

TEST_CASE("scan_rtti_image8", "[scanners]")
{
    // A 1x1 PPM image followed by an embedded RTTI Image8 record.
    std::ifstream fixture(test_dir() / "rtti_image8.hex");
    REQUIRE(fixture.is_open());
    std::vector<uint8_t> image;
    unsigned int byte;
    while (fixture >> std::hex >> byte) {
        REQUIRE(byte <= UINT8_MAX);
        image.push_back(static_cast<uint8_t>(byte));
    }
    REQUIRE(image.size() == 35);
    REQUIRE(std::string_view(reinterpret_cast<const char *>(image.data()), 11) == "P6\n1 1\n255\n");
    REQUIRE(std::string_view(reinterpret_cast<const char *>(image.data() + 14), 7) == "Image8\n");

    auto outdir = test_scanner(
        scan_rtti, new sbuf_t(pos0_t(), image.data(), image.size()));

    std::vector<std::filesystem::path> carved;
    for (const auto &entry :
         std::filesystem::recursive_directory_iterator(outdir / "rtti")) {
        if (entry.is_regular_file()) {
            carved.push_back(entry.path());
        }
    }
    REQUIRE(carved.size() == 1);

    std::ifstream input(carved.front(), std::ios::binary);
    const std::string actual((std::istreambuf_iterator<char>(input)),
                             std::istreambuf_iterator<char>());
    std::string expected = "P6\n2 1\n255\n";
    expected.append("\xff\x00\x00\x00\xff\x00", 6);
    REQUIRE(actual == expected);
}

TEST_CASE("scan_rtti_rejects_truncated_image8", "[scanners]")
{
    const std::vector<uint8_t> truncated = {
        'I', 'm', 'a', 'g', 'e', '8', '\n',
        2, 0, 0, 0, 2, 0, 0, 0,
        255, 0, 0
    };
    auto outdir = test_scanner(
        scan_rtti, new sbuf_t(pos0_t(), truncated.data(), truncated.size()));
    REQUIRE_FALSE(std::filesystem::exists(outdir / "rtti"));
}

TEST_CASE("scan_rtti_accepts_documented_portrait_dimensions", "[scanners]")
{
    constexpr size_t width = 640;
    constexpr size_t height = 800;
    std::vector<uint8_t> image = {
        'I', 'm', 'a', 'g', 'e', '8', '\n',
        0x80, 0x02, 0, 0, 0x20, 0x03, 0, 0
    };
    image.resize(image.size() + width * height * 3);

    const auto outdir = test_scanner(
        scan_rtti, new sbuf_t(pos0_t(), image.data(), image.size()));
    size_t carved_files = 0;
    for (const auto &entry :
         std::filesystem::recursive_directory_iterator(outdir / "rtti")) {
        if (entry.is_regular_file()) {
            carved_files++;
            REQUIRE(entry.file_size() ==
                    std::string("P6\n640 800\n255\n").size() + width * height * 3);
        }
    }
    REQUIRE(carved_files == 1);
}

TEST_CASE("scan_vcard", "[scanners]") {
    auto *sbufp = map_file( "john_jakes.vcf" );
    auto outdir = test_scanner(scan_vcard, sbufp); // deletes sbuf2

    /* Read the output */
    std::string fname = "john_jakes.vcf____-0.vcf";
#ifdef _WIN32
    fname = "Z__home_user_bulk_extractor_src_tests_" + fname;
#endif
    REQUIRE( std::filesystem::exists( outdir / "vcard" / "000" / fname ) == true);
}

TEST_CASE("scan_vin_validation", "[scanners]") {
    /* Test VIN validation with various valid VINs */
    const char* valid_vins[] = {
        "1HGBH41JXMN109186",  // Honda Accord
        "JH4DB1561NS000565",  // Acura Integra
        "5GZCZ43D13S812715",  // Saturn Vue
        "WBA3A5C57CFJ89971",  // BMW 328i
        "3N16HT7Y2XA633577",  // Year code X
        "JTE4Z6FX8XB289122",  // Year code X
        NULL
    };
    
    for (int i = 0; valid_vins[i] != NULL; i++) {
        REQUIRE(valid_vin(valid_vins[i], 17) == true);
    }
    
    /* Test invalid VINs */
    const char* invalid_vins[] = {
        "1FAHP3K2XCL277509",  // Invalid check digit
        "1FAHP3Q2XCL277509",  // Contains Q
        "12345678901234567",  // All numeric
        "1HGBH41JxMN109186",  // Contains lowercase
        "1HGBH41JXUN109186",  // Invalid year code U (position 10)
        "1HGBH41JXZN109186",  // Invalid year code Z (position 10)
        "1HGBH41JX0N109186",  // Invalid year code 0 (position 10)
        NULL
    };
    
    for (int i = 0; invalid_vins[i] != NULL; i++) {
        REQUIRE(valid_vin(invalid_vins[i], strlen(invalid_vins[i])) == false);
    }
}

TEST_CASE("scan_vin1", "[scanners]") {
    /* Test VIN scanner with VINs in labeled context */
    auto *sbufp = new sbuf_t("VIN: 1HGBH41JXMN109186\nChassis number: JH4DB1561NS000565\nFrame #5GZCZ43D13S812715");
    auto outdir = test_scanner(scan_vehicle, sbufp); // deletes sbufp
    
    auto vin_txt = getLines( outdir / "vin.txt" );
    
    REQUIRE( requireFeature(vin_txt, "1HGBH41JXMN109186") );
    REQUIRE( requireFeature(vin_txt, "JH4DB1561NS000565") );
    REQUIRE( requireFeature(vin_txt, "5GZCZ43D13S812715") );
}

TEST_CASE("scan_vin2", "[scanners]") {
    /* Test VIN scanner with standalone VINs in sentences */
    auto *sbufp = new sbuf_t("The vehicle WBA3A5C57CFJ89971 was found at the scene. "
                             "Additional inventory includes: 1G1ZT53826F109149, JN1AV7AR4EM700084.");
    auto outdir = test_scanner(scan_vehicle, sbufp); // deletes sbufp
    
    auto vin_txt = getLines( outdir / "vin.txt" );
    
    REQUIRE( requireFeature(vin_txt, "WBA3A5C57CFJ89971") );
    REQUIRE( requireFeature(vin_txt, "1G1ZT53826F109149") );
    REQUIRE( requireFeature(vin_txt, "JN1AV7AR4EM700084") );
}

TEST_CASE("scan_vin3", "[scanners]") {
    /* Test that invalid VINs are not captured */
    auto *sbufp = new sbuf_t("Invalid VIN: 1FAHP3K2XCL277509\n"  // wrong check digit
                             "Contains Q: 1FAHP3Q2XCL277509\n"     // invalid character
                             "All numeric: 12345678901234567\n"   // all digits
                             "Lowercase: 1HGBH41JxMN109186");      // has lowercase
    auto outdir = test_scanner(scan_vehicle, sbufp); // deletes sbufp
    
    auto vin_txt = getLines( outdir / "vin.txt" );
    
    // Check that these invalid VINs are NOT in the output
    // Check each line rather than using requireFeature which expects to find things
    for (const auto &line : vin_txt) {
        REQUIRE( !has(line, "1FAHP3K2XCL277509") );
        REQUIRE( !has(line, "1FAHP3Q2XCL277509") );
        REQUIRE( !has(line, "12345678901234567") );
        REQUIRE( !has(line, "1HGBH41JxMN109186") );
    }
}

TEST_CASE("scan_vin_json", "[scanners]") {
    /* Test VIN scanner with JSON file containing VINs */
    auto *sbufp = map_file("test_synthetic_vin.json");
    auto outdir = test_scanner(scan_vehicle, sbufp); // deletes sbufp
    
    auto vin_txt = getLines( outdir / "vin.txt" );
    
    // Sample of valid VINs that should be found
    REQUIRE( requireFeature(vin_txt, "JHM4VC8C44W771260") );
    REQUIRE( requireFeature(vin_txt, "1FTXXM8B8F8155443") );
    REQUIRE( requireFeature(vin_txt, "3N16HT7Y2XA633577") );
    REQUIRE( requireFeature(vin_txt, "JTE4Z6FX8XB289122") );
    
    // Invalid VINs that should NOT be found. Check manually
    bool found_invalid1 = false;
    bool found_invalid2 = false;
    
    for (const auto &line : vin_txt) {
        if (has(line, "1FAHP3K2XCL277509")) found_invalid1 = true;
        if (has(line, "WBSR9ZMN9VX8391I3")) found_invalid2 = true;
    }
    
    REQUIRE( !found_invalid1 );  // Should NOT find invalid check digit
    REQUIRE( !found_invalid2 );  // Should NOT find VIN with 'I'
}

TEST_CASE("scan_vin_year_codes", "[scanners]") {
    /* Test valid VINs with various year codes */
    auto *sbufp = new sbuf_t("Year X (2029): 3N16HT7Y2XA633577\n"
                             "Year W (2028): JHM4VC8C44W771260\n"
                             "Year 5 (2005): 5GZCZ43D13S812715");
    auto outdir = test_scanner(scan_vehicle, sbufp); // deletes sbufp
    
    auto vin_txt = getLines( outdir / "vin.txt" );
    
    REQUIRE( requireFeature(vin_txt, "3N16HT7Y2XA633577") );
    REQUIRE( requireFeature(vin_txt, "JHM4VC8C44W771260") );
    REQUIRE( requireFeature(vin_txt, "5GZCZ43D13S812715") );
}

TEST_CASE("scan_vin_context", "[scanners]") {
    /* Test that VINs in hex dump context are rejected */
    auto *sbufp = new sbuf_t("FFFFFFFF1HGBH41JXMN109186FFFFFFFF\n"
                             "Normal context: WBA3A5C57CFJ89971 is valid.");
    auto outdir = test_scanner(scan_vehicle, sbufp); // deletes sbufp
    
    auto vin_txt = getLines( outdir / "vin.txt" );
    
    // The hex dump VIN should be filtered out. Check it's NOT there.
    bool found_hex_vin = false;
    bool found_normal_vin = false;
    
    for (const auto &line : vin_txt) {
        if (has(line, "1HGBH41JXMN109186")) found_hex_vin = true;
        if (has(line, "WBA3A5C57CFJ89971")) found_normal_vin = true;
    }
    
    REQUIRE( !found_hex_vin );   // Should NOT find the hex context VIN
    REQUIRE( found_normal_vin ); // Should find the normal context VIN
}

TEST_CASE("scan_wordlist", "[scanners]") {
    auto *sbufp = map_file( "john_jakes.vcf" );
    auto outdir = test_scanner(scan_wordlist, sbufp); // deletes sbufp

    /* Read the output */
    auto wordlist_txt = getLines( outdir / "wordlist_dedup_1.txt");
    REQUIRE( wordlist_txt[0] == "States" );
    REQUIRE( wordlist_txt[1] == "America" );
    REQUIRE( wordlist_txt[2] == "Company" );
}

TEST_CASE("scan_winprefetch", "[scanners]") {
    auto *sbufp = map_file( "test_winprefetch.raw" );
    auto outdir = test_scanner(scan_winprefetch, sbufp); // deletes sbufp

    auto prefetch_txt = getLines( outdir / "winprefetch.txt");
    REQUIRE( requireFeature(prefetch_txt, "3584\tRUNDLL32.EXE" ));
}

TEST_CASE("scan_zip", "[scanners]") {
    std::vector<scanner_t *>scanners = {scan_email, scan_zip };
    auto *sbufp = map_file( "testfilex.docx" );
    auto outdir = test_scanners( scanners, sbufp); // deletes sbuf2
    auto email_txt = getLines( outdir / "email.txt" );
    REQUIRE( std::filesystem::exists( outdir / "zip_carved/000/testfilex.docx____-0-ZIP-0__Content_Types_.xml") == true);
    REQUIRE( requireFeature(email_txt,"1771-ZIP-402\tuser_docx@microsoftword.com"));
    REQUIRE( requireFeature(email_txt,"2396-ZIP-1012\tuser_docx@microsoftword.com"));
}

TEST_CASE("zip_carve_filename_limit", "[scanners]") {
    const std::string name(100, 'a');
    const auto carved = zip_carve_filename(name);
    REQUIRE(carved.size() == 64);
    REQUIRE(carved.front() == '_');
    REQUIRE(zip_carve_filename("dir\\file") == "_dir_file");
}

TEST_CASE("zip_depth_counts_only_zip_recursion", "[scanners]") {
    REQUIRE(zip_depth(pos0_t("0")) == 0);
    REQUIRE(zip_depth(pos0_t("0-ZIP-0")) == 1);
    REQUIRE(zip_depth(pos0_t("0-ZIP-0-GZIP-0-ZIP-0")) == 2);
}
