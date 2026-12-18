// https://github.com/catchorg/Catch2/blob/master/docs/tutorial.md#top
#define CATCH_CONFIG_CONSOLE_WIDTH 120
#define DO_NOT_USE_WMAIN

/****************************************************************
 * test_be2.cpp:
 * - Test cases that require the use of a scanner_set (with phases)
 ****************************************************************/

#include "config.h"

#include <cctype>
#include <cstring>
#include <array>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <filesystem>
#include <cstdio>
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
#ifdef USE_RAR
#include "rar/rar.hpp"
#endif

#ifdef USE_RAR
class RarUnpackTest {
  public:
    static void table_run(unsigned int symbol, unsigned int count, unsigned int remaining)
    {
        ComprDataIO io;
        Unpack unpack(&io);
        size_t bits = 0;
        const auto append = [&](unsigned int value, unsigned int width) {
            for (unsigned int bit = width; bit > 0; --bit, ++bits)
                unpack.InBuf[bits / 8] |= ((value >> (bit - 1)) & 1) << (7 - bits % 8);
        };
        append(0, 2);  // LZ block with a fresh previous table.
        for (unsigned int i = 0; i < BC; ++i)
            append(5, 4);  // All 20 symbols have their five-bit canonical codes.

        const bool repeat = symbol < 18;
        const unsigned int prefix = HUFF_TABLE_SIZE - remaining;
        for (unsigned int i = 0; i < prefix; ++i)
            append(repeat && i + 1 == prefix ? 7 : 0, 5);
        append(symbol, 5);
        append(count - (symbol % 2 == 0 ? 3 : 11), symbol % 2 == 0 ? 3 : 7);

        unpack.ReadTop = BitInput::MAX_SIZE;  // Padded input avoids a refill.
        if (repeat && prefix == 0) {
            REQUIRE_FALSE(unpack.ReadTables());
            REQUIRE_FALSE(unpack.TablesRead);
            return;
        }
        REQUIRE(unpack.ReadTables());
        REQUIRE(unpack.TablesRead);
        REQUIRE(static_cast<size_t>(unpack.InAddr * 8 + unpack.InBit) == bits);
        for (unsigned int i = 0; i < HUFF_TABLE_SIZE; ++i)
            REQUIRE(unpack.UnpOldTable[i] == (repeat && i + 1 >= prefix ? 7 : 0));
    }

    static void copy_across_window_boundary()
    {
        constexpr byte canary = 0x5a;
        constexpr unsigned int length = MAX_LZ_MATCH + 30;
        constexpr size_t canary_size = length;
        std::vector<byte> window(MAXWINSIZE + canary_size, canary);
        ComprDataIO io;
        Unpack unpack(&io);
        unpack.Init(window.data());

        unpack.UnpPtr = MAXWINSIZE - MAX_LZ_MATCH - 1;
        window[unpack.UnpPtr - 1] = 0xa5;
        unpack.CopyString(length, 1);

        const unsigned int tail_start = MAXWINSIZE - MAX_LZ_MATCH - 1;
        const unsigned int wrapped = length - (MAXWINSIZE - tail_start);
        REQUIRE(unpack.UnpPtr == wrapped);
        for (unsigned int pos = tail_start; pos < MAXWINSIZE; pos++)
            REQUIRE(window[pos] == 0xa5);
        for (unsigned int pos = 0; pos < wrapped; pos++)
            REQUIRE(window[pos] == 0xa5);
        for (size_t pos = MAXWINSIZE; pos < window.size(); pos++)
            REQUIRE(window[pos] == canary);
    }
};

TEST_CASE("RAR filename decoding accepts an empty destination", "[rar]")
{
    EncodeFileName decoder;
    decoder.Decode(nullptr, nullptr, 0, nullptr, 0);
}

TEST_CASE("RAR Huffman runs stop at the table boundary", "[rar]")
{
    for (unsigned int symbol = 16; symbol <= 19; ++symbol) {
        for (const unsigned int count : {symbol % 2 == 0 ? 3U : 11U,
                                         symbol % 2 == 0 ? 10U : 138U}) {
            for (const unsigned int remaining : {1U, count - 1, count})
                RarUnpackTest::table_run(symbol, count, remaining);
        }
    }
    // The GCC 15 diagnostic concerns an optimized write with 20 entries left.
    RarUnpackTest::table_run(19, 138, 20);
}

TEST_CASE("RAR Huffman repeats require a preceding entry", "[rar]")
{
    RarUnpackTest::table_run(16, 3, HUFF_TABLE_SIZE);
    RarUnpackTest::table_run(17, 138, HUFF_TABLE_SIZE);
}
#endif

#include "test_be.h"

struct Check {
    Check(const Check &ck):fname(ck.fname),feature(ck.feature){};
    Check &operator=(const Check &ck) = delete;

    Check(std::string fname_, Feature feature_):
        fname(fname_), feature(feature_) {};
    std::string fname;
    Feature feature;                    // defined in be20_api/feature_recorder.h
};

TEST_CASE("test_validate", "[phase1]" ) {
    scanner_config sc;

    sc.outdir = NamedTemporaryDirectory();
    sc.enable_all_scanners();
    feature_recorder_set::flags_t frs_flags;
    frs_flags.pedantic = true;          // for testing

    auto *xreport = new dfxml_writer(sc.outdir / "report.xml", false);

    scanner_set ss(sc, frs_flags, xreport);
    ss.add_scanners(scanners_builtin);
    ss.apply_scanner_commands();
    ss.phase_scan();
    ss.shutdown();
    delete xreport;
}


static std::string normalize_embedded_position(std::string value, const std::string &position)
{
    for (const char delimiter : {'-', '.', '_', '/'}) {
        const std::string from = "/" + position + delimiter;
        for (size_t at = 0; (at = value.find(from, at)) != std::string::npos; at += 3) {
            value.replace(at, from.size(), "/<>" + std::string(1, delimiter));
        }
    }
    return value;
}

bool feature_match(const Feature &feature, const std::string &line, size_t delta=0)
{
    auto words = split(line, '\t');
    if (words.size() <2 || words.size() > 3) return false;

    if (debug) std::cerr << "check line=" << line << std::endl;

    std::string pos = feature.pos.str();
    if ( pos.size() > 2 ){
        if (ends_with(pos,"-0")) {
            pos.resize(pos.size()-2);
        }
        if (ends_with(pos,"|0")) {
            pos.resize(pos.size()-2);
        }
    }

    const bool position_matches = delta > 0 && !feature.pos.path.empty() &&
        std::isdigit(static_cast<unsigned char>(feature.pos.path[0]))
        ? position_shifted_by(feature.pos.path, words[0], delta)
        : pos0_t(words[0]) == feature.pos;
    if (!position_matches) {
        if (debug) std::cerr << "  pos " << feature.pos.str() << " does not match '" << words[0] << "'" << std::endl;
        return false;
    }

    const std::string expected_feature = delta > 0
        ? normalize_embedded_position(feature.feature, feature.pos.path) : feature.feature;
    const std::string actual_feature = delta > 0
        ? normalize_embedded_position(words[1], words[0]) : words[1];
    if (actual_feature != expected_feature) {
        if (debug)std::cerr << "  feature '" << feature.feature << "' does not match feature '" << words[1] << "'" << std::endl;
        return false;
    }

    std::string ctx = delta > 0
        ? normalize_embedded_position(feature.context, feature.pos.path) : feature.context;
    if (words.size()==2) return ctx=="";

    const std::string actual_context = delta > 0
        ? normalize_embedded_position(words[2], words[0]) : words[2];

    if ( (ctx=="") || (ctx==actual_context) )  return true;

    if (debug) std::cerr << "  context '" << ctx << "' (len=" << ctx.size() << ") "
                         << "does not match context '" << actual_context << "' (" << actual_context.size() << ")\n";

    if ( ends_with(ctx, "*") ) {
        ctx.resize(ctx.size()-1 );
        if (starts_with(actual_context, ctx )){
            return true;
        }
        if (debug) std::cerr << "  context did not start with '" << ctx << "'\n";
    } else {
        if (debug) std::cerr << "  context does not end with *\n";
    }

    return false;
}


/* Look for a line in a file and print an error if not found */
void grep(const std::string str, std::filesystem::path fname )
{
    for (int pass=0 ; pass<2 ; pass++){
        std::string line;
        std::ifstream inFile;
        inFile.open(fname);
        if (!inFile.is_open()) {
            std::cerr << "could not open: " << fname << std::endl;
            throw std::runtime_error("Could not open: "+fname.string());
        }
        while (std::getline(inFile, line)) {
            switch (pass) {
            case 0:
                if (line.find(str) != std::string::npos){
                    return;             // found!
                }
                break;
            case 1:
                std::cerr << fname << ":" << line << std::endl; // print the entire file the second time through
                break;
            }
        }
    }
    std::cerr << "**** did not find: " << str << std::endl;
    REQUIRE(false);
}

/* Look for a line in a file and print an error if not found */
void grep(const Feature &feature, std::filesystem::path fname, size_t delta)
{
    for (int pass=0 ; pass<2 ; pass++){
        std::string line;
        std::ifstream inFile;
        inFile.open(fname);
        if (!inFile.is_open()) {
            std::cerr << "could not open: " << fname << std::endl;
            throw std::runtime_error("Could not open: "+fname.string());
        }
        while (std::getline(inFile, line)) {
            switch (pass) {
            case 0:
                if (feature_match(feature, line, delta)){
                    return;             // found!
                }
                break;
            case 1:
                std::cerr << fname << ":" << line << std::endl; // print the file the second time through
                break;
            }
        }
    }
    std::cerr << "**** did not find"
              << " pos=" << feature.pos
              << " feature=" << feature.feature
              << " context=" << feature.context
              << std::endl;
    REQUIRE(false);
}

/*
 * Run all of the built-in scanners on a specific image, look for the given features, and return the directory.
 * These are run single-threading for ease of debugging.
 */
static std::filesystem::path validate_once(const std::string &image_fname,
                                           const std::vector<Check> &expected,
                                           bool recurse,
                                           size_t offset,
                                           size_t prefix_size)
{
    int start_sbuf_count = sbuf_t::sbuf_count;

    debug = getenv_debug("DEBUG");
    bulk_extractor_set_debug();           // Set from getenv
    sbuf_t::debug_range_exception = true; // make sure this is explicitly set
    scanner_config sc;

    sc.outdir           = NamedTemporaryDirectory();
    sc.dedupe_mode = scanner_config::dedupe_mode_t::LEGACY;
    sc.enable_all_scanners();
    sc.allow_recurse    = recurse;

    std::cerr << "## image_fname: " << image_fname << " outdir: " << sc.outdir << std::endl;

    if (offset == 0 && prefix_size == 0) {
        sc.input_fname = test_dir() / image_fname;
    } else {
        const std::filesystem::path offset_name = sc.outdir / "offset_file";

        std::ifstream in(  test_dir() / image_fname, std::ios::binary);
        std::ofstream out(offset_name, std::ios::binary);
        REQUIRE(in.is_open());
        REQUIRE(out.is_open());
        in.seekg(offset);
        for (size_t i = 0; i < prefix_size; i++) out.put(static_cast<char>(0xa5));
        char ch;
        while (in.get(ch)) {
            out << ch;
        }
        in.close();
        out.close();
        sc.input_fname = offset_name;
    }

    feature_recorder_set::flags_t frs_flags;
    frs_flags.pedantic = true;          // for testing
    auto *xreport = new dfxml_writer(sc.outdir / "report.xml", false);
    scanner_set ss(sc, frs_flags, xreport);
    //ss.debug_flags.debug_scanners_same_thread = true; // run everything in the same thread
    ss.add_scanners(scanners_builtin);
    ss.apply_scanner_commands();

    if (image_fname != "" ) {
        try {
            auto p = image_process::open( sc.input_fname, false, 65536, 65536);
            std::stringstream strs;
            Phase1::Config cfg; // config for the image_processing system
            cfg.opt_quiet = true;       // do not need status reports
            Phase1 phase1(cfg, *p, ss, strs);
            phase1.dfxml_write_create( 0, nullptr);

            assert (ss.get_threading() == false);
            ss.phase_scan();
            phase1.phase1_run();
        } catch (image_process::NoSuchFile &e) {
            std::cerr << "sc.input_fname=" << sc.input_fname << " no such file: " << e.what() << std::endl;
            bool file_found=false;
            REQUIRE(file_found);
        }
    }
    ss.shutdown();

    /* There should be nothing in the work queue */
    assert( ss.sbufs_in_queue == 0);
    assert( ss.bytes_in_queue == 0);

    xreport->pop("dfxml");
    xreport->close();
    delete xreport;

    for (const auto &exp : expected ) {
        grep(exp.feature, sc.outdir / exp.fname, prefix_size);
    }
    REQUIRE(start_sbuf_count == sbuf_t::sbuf_count);
    return sc.outdir;
}

std::filesystem::path validate(std::string image_fname, std::vector<Check> &expected,
                               bool recurse=true, size_t offset=0)
{
    std::array<std::filesystem::path, SCANNER_TEST_OFFSETS.size()> outputs;
    for (size_t i = 0; i < SCANNER_TEST_OFFSETS.size(); i++) {
        outputs[i] = validate_once(image_fname, expected, recurse, offset,
                                   SCANNER_TEST_OFFSETS[i]);
    }
    return outputs[0];
}


bool validate_files(const std::filesystem::path &fn0, const std::filesystem::path &fn1)
{
    std::ifstream in0( fn0, std::ios::binary);
    std::ifstream in1( fn1, std::ios::binary);
    REQUIRE( in0.is_open());
    REQUIRE( in1.is_open());
    int errors = 0;
    for(size_t i=0;;i++) {
        uint8_t ch0,ch1;
        in0 >> ch0;
        in1 >> ch1;
        if (ch0 != ch1 ){
            if (errors==0) {
                std::cerr << "file 0 " << fn0 << std::endl;
                std::cerr << "file 1 " << fn1 << std::endl;
            }
            std::cerr << "i=" << i << "  ch0=" << static_cast<u_int>(ch0) << " ch1=" << static_cast<u_int>(ch1) << std::endl;
            errors += 1;
        }
        if (in0.eof() || in1.eof()) break;
    }
    return errors == 0;
}

bool validate_pcap_packet(const std::filesystem::path &fn0, const std::filesystem::path &fn1, uint32_t link_type)
{
    std::ifstream in0(fn0, std::ios::binary);
    std::ifstream in1(fn1, std::ios::binary);
    std::array<uint8_t, 24> header0, header1;
    REQUIRE(in0.read(reinterpret_cast<char *>(header0.data()), header0.size()));
    REQUIRE(in1.read(reinterpret_cast<char *>(header1.data()), header1.size()));
    REQUIRE(header1[0] == 0xd4);
    REQUIRE(header1[1] == 0xc3);
    REQUIRE(header1[2] == 0xb2);
    REQUIRE(header1[3] == 0xa1);
    REQUIRE(header1[20] == (link_type & 0xff));
    REQUIRE(header1[21] == ((link_type >> 8) & 0xff));
    REQUIRE(header1[22] == ((link_type >> 16) & 0xff));
    REQUIRE(header1[23] == ((link_type >> 24) & 0xff));
    return std::equal(std::istreambuf_iterator<char>(in0), {}, std::istreambuf_iterator<char>(in1)) &&
           in1.peek() == std::char_traits<char>::eof();
}


/**
 * These test cases run the scanners in a scanner_set with a specified disk image, and then check for all of the results.
 */


/****************************************************************
 * scan_aes
 ****************************************************************/

TEST_CASE("test_aes", "[phase1]") {
    /* Test rotation with various sign extension snaffu */
    uint8_t in[4];
    in[0] = 0;
    in[1] = 0xf1;
    in[2] = 2;
    in[3] = 0xf3;
    rotate32x8(in);
    REQUIRE(in[0] == 0xf1);
    REQUIRE(in[1] == 2);
    REQUIRE(in[2] == 0xf3);
    REQUIRE(in[3] == 0);

    /* Test rotation with various sign extension snaffu */
    in[0] = 0xff;
    in[1] = 1;
    in[2] = 0xf2;
    in[3] = 3;
    rotate32x8(in);
    REQUIRE(in[0] == 1);
    REQUIRE(in[1] == 0xf2);
    REQUIRE(in[2] == 3);
    REQUIRE(in[3] == 0xff);

    /* Try with sign extension */

    std::vector<Check> ex3 {
        Check("aes_keys.txt", Feature("496", "a2 6e 0e 4c 06 c4 bb bf 5d 62 8b c7 f8 b3 91 b6", "AES128")),
        Check("aes_keys.txt", Feature("1120", "dc d2 05 18 c4 16 c0 e2 8e d8 59 9c 86 ed e8 e6", "AES128")),
        Check("aes_keys.txt", Feature("7008", "09 23 e0 4d 40 44 57 1f 55 bf 43 bc ac 06 11 04 45 63 03 a1 52 c5 4c 16 ba a6 96 e9 a6 18 80 65", "AES256")),
        Check("aes_keys.txt", Feature("7304", "00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f 10 11 12 13 14 15 16 17 18 19 1a 1b 1c 1d 1e 1f", "AES256"))
    };
    validate("ram_2pages.bin", ex3);
}


/* print the key schedules for several AES keys and then test them */
void validate_aes128_key(uint8_t key[16])
{
    const size_t AES128_KEY_SCHEDULE_SIZE = 176;
    uint8_t schedule[AES128_KEY_SCHEDULE_SIZE];
    create_aes128_schedule(key, schedule);
#if 0
    printf("validate_aes128_key: ");
    for(int i=0; i<AES128_KEY_SCHEDULE_SIZE;i++){
        printf("%02x ",schedule[i]);
    }
    printf("\n");
#endif
    int valid = valid_aes128_schedule(schedule);
    if (debug) printf("valid schedule: %d\n",valid);
    // REQUIRE(valid==0);            shouldn't a schedule that we created ve valid?
    sbuf_t *keybuf = sbuf_t::sbuf_new(pos0_t(), schedule, sizeof(schedule), sizeof(schedule));
    if (debug) printf("histogram count: %zu (out of %zu characters)\n",keybuf->get_distinct_character_count(),sizeof(schedule));
    delete keybuf;
}

TEST_CASE("schedule_aes", "[phase1]") {
    uint8_t key1[16] {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}; // all zeros is not a valid AES key
    validate_aes128_key(key1);
    uint8_t key2[16] {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}; // 0..15 is probably not a valid AES key
    validate_aes128_key(key2);
    uint8_t key3[16] {0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3}; // repeating digits is probably not a valid aes key
    validate_aes128_key(key3);
}

/****************************************************************
 * scan_base64 and scan_json
 ****************************************************************/

TEST_CASE("test_base16json", "[phase1]") {
    std::vector<Check> ex2 {
        Check("json.txt",
              Feature( "50-BASE16-0",
                       "[{\"1\": \"one@base16_company.com\"}, "
                       "{\"2\": \"two@base16_company.com\"}, "
                       "{\"3\": \"two@base16_company.com\"}]",
                       "41e3ec783b9e2c2ffd93fe82079b3eef8579a6cd")),

        Check("email.txt",
              Feature( "50-BASE16-8",
                       "one@base16_company.com",
                       "[{\"1\": \"one@base16_company.com\"}, {\"2\": \"two@b")),

    };
    validate("test_base16json.txt", ex2);
}

/****************************************************************
 * scan_accts.flex
 ****************************************************************/


TEST_CASE("test_ccn", "[phase1]") {
    auto *sbufp = map_file( "ccns.txt" );
    auto outdir = test_scanner( scan_accts, sbufp); // deletes sbufp
    auto ccns_txt = getLines( outdir / "ccn.txt" );
    REQUIRE( requireFeature(ccns_txt,"371449635398431"));
    REQUIRE( requireFeature(ccns_txt,"378282246310005"));
}

/****************************************************************
 * scan_elf
 ****************************************************************/

TEST_CASE("test_elf", "[phase1]") {
    std::vector<Check> ex {
        Check("elf.txt", Feature( "0", "9e218cee3b190e8f59ef323b27f4d339481516e9", "<ELF class=\"ELFCLASS64\" data=\"ELFDATA2LSB\" osabi=\"ELFOSABI_NONE\" abiversion=\"0\" >*"))
    };
    validate("hello_elf", ex);

}

/****************************************************************
 * scan_gzip
 ****************************************************************/

TEST_CASE("test_gzip", "[phase1]") {
    std::vector<Check> ex3 {
        Check("email.txt", Feature( "0-GZIP-0", "hello@world.com", "hello@world.com\\012"))
    };
    validate("test_hello.gz", ex3);
}

/****************************************************************
 * scan_decmpfs and scan_lzfse
 ****************************************************************/

TEST_CASE("test_decmpfs", "[phase1]") {
    /* A file of each kind in decmpfs_apfs.raw, which tests/decmpfs_images.md describes */
    std::vector<Check> ex {
        Check("email.txt", Feature("380928-DECMPFS-1000", "type7.lzvn@example.com", " 000028 of a de type7.lzvn@example.com 029 of a decmpf")),
        Check("email.txt", Feature("389120-DECMPFS-200", "type7.stored@example.com", "05 of a decmpfs type7.stored@example.com a decmpfs test ")),
        Check("email.txt", Feature("393216-DECMPFS-65524", "chunk.boundary@example.com", "s test file\\012lin chunk.boundary@example.com ile\\012line 001873")),
        Check("email.txt", Feature("393216-DECMPFS-140000", "type8.lzvn@example.com", "cmpfs test file type8.lzvn@example.com s test file\\012lin")),
        Check("email.txt", Feature("413696-DECMPFS-66036", "type8.stored@example.com", " file\\012line 0000 type8.stored@example.com line 000015 of ")),
        Check("email.txt", Feature("483328-DECMPFS-9000", "type8.slack@example.com", " test file\\012line type8.slack@example.com  file\\012line 0002")),
        Check("email.txt", Feature("485734-LZFSE-1000", "in.the.slack@example.com", " 000028 of a de in.the.slack@example.com 9 of a decmpfs ")),
        Check("email.txt", Feature("487424-DECMPFS-1000", "type11.lzfse@example.com", " 000028 of a de type11.lzfse@example.com 9 of a decmpfs ")),
        Check("email.txt", Feature("491520-DECMPFS-200", "type11.stored@example.com", "05 of a decmpfs type11.stored@example.com  decmpfs test f")),
        Check("email.txt", Feature("495616-DECMPFS-10000", "type12.chunk0@example.com", "85 of a decmpfs type12.chunk0@example.com  decmpfs test f")),
        Check("email.txt", Feature("495616-DECMPFS-80000", "type12.chunk1@example.com", "85 of a decmpfs type12.chunk1@example.com  decmpfs test f")),
        Check("email.txt", Feature("495616-DECMPFS-140000", "type12.chunk2@example.com", "cmpfs test file type12.chunk2@example.com est file\\012line 0")),
        Check("email.txt", Feature("503808-DECMPFS-66036", "type12.stored@example.com", " file\\012line 0000 type12.stored@example.com ine 000015 of a")),
        Check("email.txt", Feature("573440-LZFSE-2500", "raw.stream@example.com", "\\012line 000071 of raw.stream@example.com e 000072 of a d")),
    };
    validate("decmpfs_apfs.raw", ex);
}

/****************************************************************
 * scan_json
 ****************************************************************/

TEST_CASE("test_json", "[phase1]") {
    std::vector<Check> ex1 {
        Check("json.txt", Feature( "0", JSON1, "ef2b5d7ee21e14eeebb5623784f73724218ee5dd")),
    };
    validate("test_json.txt", ex1);
}


/****************************************************************
 * san_jpeg & scan_rar
 ****************************************************************/

#ifdef USE_RAR
TEST_CASE("test_jpeg_rar", "[phase1]") {
    std::vector<Check> ex2 {
        Check("unrar_carved.txt",
              Feature("20-RAR-0", "unrar_carved/000/20-RAR-0_jpegs_1.jpg",
                      "<fileobject><filename>unrar_carved/000/20-RAR-0_jpegs_1.jpg</filename><filesize>7323</filesize><hashdigest type='sha1'>0be21db1315246d1617092e8ed92530c85a66e9c</hashdigest></fileobject>")),
        Check("unrar_carved.txt",
              Feature("4340-RAR-0", "unrar_carved/000/4340-RAR-0_jpegs_2.jpg",
                      "<fileobject><filename>unrar_carved/000/4340-RAR-0_jpegs_2.jpg</filename><filesize>7331</filesize><hashdigest type='sha1'>e8beb3c26d976fc30200d52d526c88553e09feac</hashdigest></fileobject>")),
        Check("unrar_carved.txt",
              Feature("8708-RAR-0", "unrar_carved/000/8708-RAR-0_jpegs_3.jpg",
                      "<fileobject><filename>unrar_carved/000/8708-RAR-0_jpegs_3.jpg</filename><filesize>7509</filesize><hashdigest type='sha1'>d77611b716c9bb5f17ffa35b294ed775724b6839</hashdigest></fileobject>")),
        Check("unrar_carved.txt",
              Feature("13259-RAR-0", "unrar_carved/000/13259-RAR-0_jpegs_4.jpg",
                      "<fileobject><filename>unrar_carved/000/13259-RAR-0_jpegs_4.jpg</filename><filesize>7599</filesize><hashdigest type='sha1'>65a1b15956227d3968d5b460c9512c54c46d80bb</hashdigest></fileobject>")),
        Check("jpeg.txt",
              Feature( "13259-RAR-0", "jpeg/000/13259-RAR-0.jpg"))

    };
    validate("jpegs.rar", ex2);
}

#ifdef USE_RAR
TEST_CASE("RAR PPM copies wrap at the dictionary boundary", "[rar]") {
    RarUnpackTest::copy_across_window_boundary();
}
#endif

TEST_CASE("RAR in-memory relative seeks are bounded", "[rar]") {
    std::array<unsigned char, 8> data{};
    File file;
    file.InitFile(data.data(), static_cast<int64>(data.size()));

    REQUIRE(file.RawSeek(4, SEEK_SET));
    REQUIRE_FALSE(file.RawSeek(std::numeric_limits<int64>::max(), SEEK_CUR));
    REQUIRE(file.Tell() == 4);
    REQUIRE_FALSE(file.RawSeek(std::numeric_limits<int64>::min(), SEEK_CUR));
    REQUIRE(file.Tell() == 4);
    REQUIRE(file.RawSeek(-4, SEEK_CUR));
    REQUIRE(file.Tell() == 0);
}
#endif

/****************************************************************
 * scan_kml
 ****************************************************************/

TEST_CASE("KML_Samples.kml","[phase1]"){
    std::vector<Check> ex4 {
        Check("kml_carved.txt",
              Feature( "0",
                       "kml_carved/000/0.kml",
                       "<fileobject><filename>kml_carved/000/0.kml</filename><filesize>35919</filesize><hashdigest type='sha1'>"
                       "cffc78e27ac32414b33d595a0fefcb971eaadaa3</hashdigest></fileobject>"))
    };
    validate("KML_Samples.kml", ex4);
}

/****************************************************************
 * scan_net
 ****************************************************************/

TEST_CASE("test_net1", "[phase1]") {
    std::vector<Check> ex2 {
        Check("ip.txt", Feature( "40", "192.168.0.91", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "40", "192.168.0.55", "struct ip R (dst) cksum-ok")),
        Check("ip_histogram.txt", Feature( "n=1", "192.168.0.91")),
        Check("ip_histogram.txt", Feature( "n=1", "192.168.0.55"))
    };
    auto outdir = validate("ntlm1.pcap", ex2, false);
    /* The output file should equal the input file */
    REQUIRE(validate_files(test_dir() / "ntlm1.pcap", outdir / "packets.pcap"));
}

TEST_CASE("test_net2", "[phase1]") {
    std::vector<Check> ex2 {
        Check("ip.txt", Feature( "40", "192.168.0.91", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "40", "192.168.0.55", "struct ip R (dst) cksum-ok")),
        Check("ip.txt", Feature( "482", "192.168.0.55", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "482", "192.168.0.91", "struct ip R (dst) cksum-ok")),
        Check("ip_histogram.txt", Feature( "n=2", "192.168.0.91")),
        Check("ip_histogram.txt", Feature( "n=2", "192.168.0.55"))
    };
    auto outdir = validate("ntlm2.pcap", ex2);
    REQUIRE(validate_files(test_dir() / "ntlm2.pcap", outdir / "packets.pcap"));
}

TEST_CASE("test_net_80211_management", "[phase1]") {
    std::vector<Check> ex2 {
        Check("ip.txt", Feature("40", "802.11", "PCAP IEEE 802.11 frame")),
        Check("wifi.txt", Feature("40", "management", "type=management subtype=beacon to_ds=no from_ds=no protected=no timestamp=*"))
    };
    auto outdir = validate("wifi_management.pcap", ex2, false);
    REQUIRE(validate_pcap_packet(test_dir() / "wifi_management.pcap", outdir / "packets_80211.pcap", DLT_IEEE802_11));
}

TEST_CASE("test_net_80211_frame_validation", "[phase1]") {
    const auto valid = [](uint16_t frame_control, size_t packet_len) {
        std::vector<uint8_t> frame(packet_len);
        frame[0] = frame_control & 0xff;
        frame[1] = frame_control >> 8;
        const sbuf_t sbuf(pos0_t(), frame.data(), frame.size());
        return scan_net_t::validIEEE80211Frame(sbuf, 0, frame.size());
    };

    REQUIRE(valid(0x0080, 24));  // management beacon
    REQUIRE(valid(0x00d4, 10));  // control acknowledgement
    REQUIRE(valid(0x00b4, 16));  // control request-to-send
    REQUIRE(valid(0x0008, 24));  // data
    REQUIRE_FALSE(valid(0x0081, 24));  // unsupported protocol version
    REQUIRE_FALSE(valid(0x000c, 24));  // reserved frame type
    REQUIRE_FALSE(valid(0x0080, 23));
    REQUIRE_FALSE(valid(0x00d4, 9));
    REQUIRE_FALSE(valid(0x00b4, 15));
    REQUIRE_FALSE(valid(0x0008, 23));
}

TEST_CASE("test_net_80211_management_pair", "[phase1]") {
    std::vector<Check> ex2 {
        Check("wifi.txt", Feature("40", "management", "type=management subtype=beacon to_ds=no from_ds=no protected=no timestamp=*")),
        Check("wifi.txt", Feature("166", "management", "type=management subtype=beacon to_ds=no from_ds=no protected=no timestamp=*"))
    };
    auto outdir = validate("wifi_management_pair.pcap", ex2, false);
    REQUIRE(validate_pcap_packet(test_dir() / "wifi_management_pair.pcap", outdir / "packets_80211.pcap", DLT_IEEE802_11));
}

TEST_CASE("test_net_80211_ipv4", "[phase1]") {
    std::vector<Check> ex2 {
        Check("ip.txt", Feature("74", "192.168.1.132", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature("74", "192.168.1.1", "struct ip R (dst) cksum-ok")),
        Check("ip.txt", Feature("40", "802.11", "PCAP IEEE 802.11 frame")),
        Check("wifi.txt", Feature("40", "data", "type=data subtype=qos-data to_ds=yes from_ds=no protected=no network=IPv4 timestamp=*"))
    };
    auto outdir = validate("wifi_ipv4.pcap", ex2, false);
    REQUIRE(validate_files(test_dir() / "wifi_ipv4.pcap", outdir / "packets_80211.pcap"));
}

TEST_CASE("test_net_80211_ipv6", "[phase1]") {
    std::vector<Check> ex2 {
        Check("ip.txt", Feature("40", "802.11", "PCAP IEEE 802.11 frame")),
        Check("wifi.txt", Feature("40", "data", "type=data subtype=qos-data to_ds=yes from_ds=no protected=no network=IPv6 timestamp=*"))
    };
    auto outdir = validate("wifi_ipv6.pcap", ex2, false);
    REQUIRE(validate_files(test_dir() / "wifi_ipv6.pcap", outdir / "packets_80211.pcap"));
}

/* Look at a file with three packets */
TEST_CASE("test_net3", "[phase1]") {
    std::vector<Check> ex2 {
        Check("ip.txt", Feature( "40", "192.168.0.91", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "40", "192.168.0.55", "struct ip R (dst) cksum-ok")),
        Check("ip.txt", Feature( "482", "192.168.0.55", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "482", "192.168.0.91", "struct ip R (dst) cksum-ok")),
        Check("ip.txt", Feature( "1010", "192.168.0.91", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "1010", "192.168.0.55", "struct ip R (dst) cksum-ok")),
        Check("ip_histogram.txt", Feature( "n=3", "192.168.0.91")),
        Check("ip_histogram.txt", Feature( "n=3", "192.168.0.55"))
    };
    validate("ntlm3.pcap", ex2);
}

/* Look at a file with three packets with an offset of 10, to see if we can find the packets even when the PCAP file header is missing */
TEST_CASE("test_net3+10", "[phase1]") {
    std::vector<Check> ex2 {
        Check("ip.txt", Feature( "30", "192.168.0.91", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "30", "192.168.0.55", "struct ip R (dst) cksum-ok")),
        Check("ip.txt", Feature( "472", "192.168.0.55", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "472", "192.168.0.91", "struct ip R (dst) cksum-ok")),
        Check("ip.txt", Feature( "1000", "192.168.0.91", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "1000", "192.168.0.55", "struct ip R (dst) cksum-ok")),
        Check("ip_histogram.txt", Feature( "n=3", "192.168.0.91")),
        Check("ip_histogram.txt", Feature( "n=3", "192.168.0.55"))
    };
    validate("ntlm3.pcap", ex2, false, 10);
}

/* Look at a file with three packets with an offset of 24, to see if we can find the packets even when the PCAP record header is missing.
 * (of course, it's only missing for one.)
 */
TEST_CASE("test_net3+24", "[phase1]") {
    std::vector<Check> ex2 {
        Check("ip.txt", Feature( "16", "192.168.0.91", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "16", "192.168.0.55", "struct ip R (dst) cksum-ok")),
        Check("ip.txt", Feature( "458", "192.168.0.55", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "458", "192.168.0.91", "struct ip R (dst) cksum-ok")),
        Check("ip.txt", Feature( "986", "192.168.0.91", "struct ip L (src) cksum-ok")),
        Check("ip.txt", Feature( "986", "192.168.0.55", "struct ip R (dst) cksum-ok")),
        Check("ip_histogram.txt", Feature( "n=3", "192.168.0.91")),
        Check("ip_histogram.txt", Feature( "n=3", "192.168.0.55"))
    };
    validate("ntlm3.pcap", ex2, false, 24);
}

TEST_CASE("test_net80", "[phase1]") {
    std::vector<Check> ex2 {
        Check("ip.txt", Feature( "40", "192.168.0.91", "struct ip L (src) cksum-ok")),
        Check("ip_histogram.txt", Feature( "n=80", "192.168.0.91"))
    };
    validate("ntlm80.pcap", ex2);
}

TEST_CASE("test_net-domexusers", "[phase1]") {
    auto *sbufp = map_file( "domexusers-2435863310-2435928846.raw" );
    REQUIRE( scan_net_t::validateEther(*sbufp, 0) == nullptr);
    REQUIRE( scan_net_t::validateEther(*sbufp, 241) == nullptr);
    REQUIRE( scan_net_t::validateEther(*sbufp, 242) != nullptr);
    REQUIRE( scan_net_t::validateEther(*sbufp, 243) == nullptr);
    REQUIRE( scan_net_t::validateEther(*sbufp, 1777) == nullptr);
    REQUIRE( scan_net_t::validateEther(*sbufp, 1778) != nullptr);
    REQUIRE( scan_net_t::validateEther(*sbufp, 1779) == nullptr);

    std::vector<Check> ex2 {
        Check("ether.txt", Feature( "242","00:0C:29:26:BB:CD", "(ether_dhost)")),
        Check("ether.txt", Feature( "242","00:50:56:E0:FE:24", "(ether_shost)")),
        Check("ether.txt", Feature( "1778","00:0C:29:26:BB:CD", "(ether_dhost)")),
        Check("ether.txt", Feature( "1778","00:50:56:E0:FE:24", "(ether_shost)")),
    };
    validate("domexusers-2435863310-2435928846.raw", ex2);
    delete sbufp;
}

/****************************************************************
 * scan_vehicle (VIN scanner)
 ****************************************************************/

TEST_CASE("test_vin", "[phase1]") {
    // Test with test_vin.txt from tests/ directory
    auto *sbufp = map_file("test_vin.txt");
    auto outdir = test_scanner(scan_vehicle, sbufp); // deletes sbufp
    auto vin_txt = getLines(outdir / "vin.txt");
    
    // Check for valid VINs that should be found
    REQUIRE(requireFeature(vin_txt, "1HGBH41JXMN109186")); 
    REQUIRE(requireFeature(vin_txt, "JH4DB1561NS000565"));
    REQUIRE(requireFeature(vin_txt, "5GZCZ43D13S812715"));
    REQUIRE(requireFeature(vin_txt, "1G1ZT53826F109149"));
    REQUIRE(requireFeature(vin_txt, "JN1AV7AR4EM700084"));
    REQUIRE(requireFeature(vin_txt, "WBA3A5C57CFJ89971"));
    REQUIRE(requireFeature(vin_txt, "1G1ZC5EB1AF319310"));
}

TEST_CASE("test_vin_json", "[phase1]") {
    // Test with JSON file containing valid VINs
    auto *sbufp = map_file("test_synthetic_vin.json");
    auto outdir = test_scanner(scan_vehicle, sbufp); // deletes sbufp
    auto vin_txt = getLines(outdir / "vin.txt");
    
    // All 20 valid VINs should be found
    REQUIRE(requireFeature(vin_txt, "JHM4VC8C44W771260"));
    REQUIRE(requireFeature(vin_txt, "1FTXXM8B8F8155443"));
    REQUIRE(requireFeature(vin_txt, "1VW5YT94XT7786050"));
    REQUIRE(requireFeature(vin_txt, "WDDDZE8T2FE673778"));
    REQUIRE(requireFeature(vin_txt, "2HGD3M0VXA2309150"));
    REQUIRE(requireFeature(vin_txt, "JT2BLVDC935818618"));
    REQUIRE(requireFeature(vin_txt, "JM17BYNMXEB546612"));
    REQUIRE(requireFeature(vin_txt, "1VWCED9V6AF123706"));
    REQUIRE(requireFeature(vin_txt, "1FA9E8VK9SM011548"));
    REQUIRE(requireFeature(vin_txt, "3N16HT7Y2XA633577"));
    REQUIRE(requireFeature(vin_txt, "JHM6AHXD7GG787155"));
    REQUIRE(requireFeature(vin_txt, "WDDGRT383SR187648"));
    REQUIRE(requireFeature(vin_txt, "1J41ZET65FF647808"));
    REQUIRE(requireFeature(vin_txt, "JTE4Z6FX8XB289122"));
    REQUIRE(requireFeature(vin_txt, "SALKM6WA2L1744044"));
    REQUIRE(requireFeature(vin_txt, "1J4ME0YM8GA394565"));
    REQUIRE(requireFeature(vin_txt, "2C340F138HJ566120"));
    REQUIRE(requireFeature(vin_txt, "2HG87252178986876"));
    REQUIRE(requireFeature(vin_txt, "5GZCZ43D13S812715"));
    REQUIRE(requireFeature(vin_txt, "JTE7U4XT3NZ811901"));
}

TEST_CASE("test_vin_odt", "[phase1]") {
    // Test with Open Document Text file containing VINs in a table
    // Extraction of VINs from structured documents (needs zip decompression)
    std::vector<Check> ex {
        Check("vin.txt", Feature("3263-ZIP-7230", "JHM4VC8C44W771260", "style-name=\"P5\">JHM4VC8C44W771260</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-7687", "1FTXXM8B8F8155443", "style-name=\"P5\">1FTXXM8B8F8155443</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-8142", "1VW5YT94XT7786050", "style-name=\"P5\">1VW5YT94XT7786050</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-8598", "WDDDZE8T2FE673778", "style-name=\"P5\">WDDDZE8T2FE673778</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-9053", "2HGD3M0VXA2309150", "style-name=\"P5\">2HGD3M0VXA2309150</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-9510", "JT2BLVDC935818618", "style-name=\"P5\">JT2BLVDC935818618</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-9967", "JM17BYNMXEB546612", "style-name=\"P5\">JM17BYNMXEB546612</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-10423", "1VWCED9V6AF123706", "style-name=\"P5\">1VWCED9V6AF123706</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-10879", "1FA9E8VK9SM011548", "style-name=\"P5\">1FA9E8VK9SM011548</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-11335", "3N16HT7Y2XA633577", "style-name=\"P5\">3N16HT7Y2XA633577</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-11790", "JHM6AHXD7GG787155", "style-name=\"P5\">JHM6AHXD7GG787155</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-12245", "WDDGRT383SR187648", "style-name=\"P5\">WDDGRT383SR187648</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-12701", "1J41ZET65FF647808", "style-name=\"P5\">1J41ZET65FF647808</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-13158", "2C340F138HJ566120", "style-name=\"P5\">2C340F138HJ566120</text:p></table")),
        Check("vin.txt", Feature("3263-ZIP-13614", "2HG87252178986876", "style-name=\"P5\">2HG87252178986876</text:p></table"))
    };
    validate("test_vin_doc.odt", ex);
}

/****************************************************************
 * scan_winpe
 ****************************************************************/

TEST_CASE("test_winpe", "[phase1]") {
    std::vector<Check> ex2 {
        Check("winpe.txt", Feature( "0",
                                    "074b9b371de190a96fb0cb987326cd238142e9d1",
                                    "<PE><FileHeader Machine=\"IMAGE_FILE_MACHINE_I386*"))
    };
    validate("hello_win64_exe", ex2);
}

TEST_CASE("winpe hashes short sbufs", "[phase1]") {
    std::unique_ptr<sbuf_t> source(map_file("hello_win64_exe"));
    constexpr size_t short_size = 512;
    REQUIRE(source->bufsize >= short_size);
    auto *short_pe = sbuf_t::sbuf_malloc(source->pos0, short_size, short_size);
    std::memcpy(short_pe->malloc_buf(), source->get_buf(), short_size);

    const auto outdir = test_scanner(scan_winpe, short_pe);
    REQUIRE(requireFeature(getLines(outdir / "winpe.txt"), "<PE>"));
    for (const auto &line : getLines(outdir / "alerts.txt")) {
        REQUIRE(line.find("sbuf_t::range_exception_t") == std::string::npos);
    }
}

TEST_CASE("winpe skips carves beyond the sbuf", "[phase1]") {
    std::unique_ptr<sbuf_t> source(map_file("hello_win64_exe"));
    REQUIRE(source->bufsize >= 0x3c + sizeof(uint32_t));
    constexpr size_t omitted_size = 4096;
    REQUIRE(source->bufsize > omitted_size);
    REQUIRE(source->bufsize <= std::numeric_limits<uint32_t>::max());
    const size_t scan_size = source->bufsize - omitted_size;
    auto *patched = sbuf_t::sbuf_malloc(source->pos0, scan_size, scan_size);
    std::memcpy(patched->malloc_buf(), source->get_buf(), scan_size);

    // Point the PE certificate table beyond the bytes available to this scanner call.
    const size_t optional_header_offset = source->get32u(0x3c) + 4 + 20;
    REQUIRE(optional_header_offset + sizeof(uint16_t) <= source->bufsize);
    const uint16_t optional_header_magic = source->get16u(optional_header_offset);
    REQUIRE((optional_header_magic == 0x10b || optional_header_magic == 0x20b));
    const size_t data_directory_offset = optional_header_offset
        + (optional_header_magic == 0x10b ? 96 : 112);
    const size_t certificate_directory_offset = data_directory_offset + 4 * 8;
    REQUIRE(certificate_directory_offset + 8 <= scan_size);
    constexpr uint32_t certificate_size = 512;
    const uint32_t certificate_offset = static_cast<uint32_t>(source->bufsize - certificate_size);
    auto *bytes = static_cast<uint8_t *>(patched->malloc_buf());
    for (size_t i = 0; i < sizeof(certificate_offset); i++) {
        bytes[certificate_directory_offset + i] = (certificate_offset >> (i * 8)) & 0xff;
    }
    for (size_t i = 0; i < sizeof(certificate_size); i++) {
        bytes[certificate_directory_offset + 4 + i] = (certificate_size >> (i * 8)) & 0xff;
    }

    const auto outdir = test_scanner(scan_winpe, patched);
    REQUIRE(requireFeature(getLines(outdir / "winpe.txt"), "<PE>"));
    for (const auto &line : getLines(outdir / "alerts.txt")) {
        REQUIRE(line.find("sbuf_t::range_exception_t") == std::string::npos);
    }
    REQUIRE_FALSE(std::filesystem::exists(outdir / "winpe_carved"));
}
