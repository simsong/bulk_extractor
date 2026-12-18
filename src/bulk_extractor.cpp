/*
 * main.cpp
 *
 * The main() for bulk_extractor.
 * This has all of the code and global variables that aren't needed when BE is running as a library.
 */

#include "config.h"

#include <ctype.h>
#include <fcntl.h>
#include <set>
#include <setjmp.h>
#include <vector>
#include <queue>
#include <string_view>
#include <unistd.h>
#include <cctype>
#include <cstdlib>

#if defined(HAVE_MCHECK) && defined(HAVE_MCHECK_H)
#include <mcheck.h>
#else
void mtrace(){}
void muntrace(){}
#endif

// Open standard input in binary mode by default on Win32.
// See http://gnuwin32.sourceforge.net/compile.html for more
#ifdef _WIN32
int _CRT_fmode = _O_BINARY;
#endif

#include "dfxml_cpp/src/dfxml_writer.h"
#include "dfxml_cpp/src/hash_t.h"  // needs config.h

#include "be20_api/aftimer.h"
#include "be20_api/scanner_params.h"
#include "be20_api/scanner_set.h"
#include "be20_api/utils.h"             // needs config.h
#include "be20_api/word_and_context_list.h"
#include "be20_api/path_printer.h"
#include <limits>

#include "bulk_extractor.h"
#include "bulk_extractor_logging.h"
#include "image_process.h"
#include "phase1.h"

/* Bring in the definitions  */
#include "bulk_extractor_scanners.h"
#include "bulk_extractor_restarter.h"

#include "cxxopts.hpp"

/****************************************************************
 *** Usage for the stand-alone program
 ****************************************************************/

#if 0
    std::cout << "\nTuning parameters:\n";
    std::cout << "   -S fr:<name>:window=NN   specifies context window for recorder to NN\n";
    std::cout << "   -S fr:<name>:window_before=NN  specifies context window before to NN for recorder\n";
    std::cout << "   -S fr:<name>:window_after=NN   specifies context window after to NN for recorder\n";
    std::cout << "   -m <max>     - maximum number of minutes to wait after all data read\n";
    std::cout << "                  default is " << cfg.max_bad_alloc_errors << "\n";
}
#endif

[[noreturn]] void throw_FileNotFoundError( const std::string &fname )
{
    std::cerr << "Cannot open: " << fname << std::endl ;
    throw std::runtime_error( "Cannot open file" );
}

namespace {
struct logging_shutdown {
    ~logging_shutdown() { bulk_extractor::logging::shutdown(); }
};
}

/**
 * scaled_stoi64:
 * Like a normal stoi, except it can handle modifies k, m, and g
 */


/*
 * Make sure that the filename provided is sane.
 * That is, do not allow the analysis of a *.E02 file...
 */
void validate_path( const std::filesystem::path fn)
{
#ifdef _WIN32
    const bool raw_device = process_raw::is_windows_raw_device_path(fn.string());
#else
    const bool raw_device = false;
#endif
    if (!raw_device && !std::filesystem::exists(fn)) {
        std::cerr << "file does not exist: " << fn << std::endl ;
        throw std::runtime_error( "file not found." );
    }
    if ( fn.extension()=="E02" || fn.extension()=="e02" ){
        std::cerr << "Error: invalid file name" << std::endl ;
        std::cerr << "Do not use bulk_extractor to process individual EnCase files." << std::endl ;
        std::cerr << "Instead, just run bulk_extractor with FILENAME.E01" << std::endl ;
        std::cerr << "The other files in an EnCase multi-volume archive will be opened" << std::endl ;
        std::cerr << "automatically." << std::endl ;
        throw std::runtime_error( "run on E02." );
    }
}

#ifdef _WIN32
static bool is_windows_drive_root(std::string_view path)
{
    return path.size() == 3 && std::isalpha(static_cast<unsigned char>(path[0])) &&
        path[1] == ':' && (path[2] == '\\' || path[2] == '/');
}
#endif

/**
 * Create the dfxml output
 */

std::string be_hash_name {"sha1"};
static void add_if_present( std::vector<std::string> &scanner_dirs,const std::string &dir)
{
    if ( access( dir.c_str(),O_RDONLY) == 0){
        scanner_dirs.push_back( dir);
    }
}

std::string ns_to_sec(uint64_t ns)
{
    uint64_t sec100     = ns / (1000*1000*1000 / 100);
    uint64_t hundredths = sec100 % 10;
    uint64_t tens       = (sec100 % 100) / 10;

    return std::to_string(sec100/100) + std::string(".") +std::to_string(tens) + std::to_string(hundredths);
}

void bulk_extractor_set_debug()
{
    sbuf_t::debug_range_exception = getenv_debug("DEBUG_SBUF_RANGE_EXCEPTION");
    sbuf_t::debug_alloc           = getenv_debug("DEBUG_SBUF_ALLOC");
    sbuf_t::debug_leak            = getenv_debug("DEBUG_SBUF_LEAK");
}

bool RUNNING_UNDER_CATCH = false;
int bulk_extractor_main( std::ostream &cout, std::ostream &cerr, int argc,char * const *argv)
{
    bulk_extractor_set_debug();
    int64_t start_sbuf_count = sbuf_t::sbuf_count;

    mtrace();
    const auto original_argc = argc;
    const auto original_argv = argv;

    // Only print these warnings if not running under catch
    if (RUNNING_UNDER_CATCH == false ){
#ifdef HAVE_ADDRESS_SANITIZER
        cerr << "*** compiled with address sanitizer" << std::endl;
#endif
#ifdef HAVE_THREAD_SANITIZER
        cerr << "*** compiled with thread sanitizer" << std::endl;
#endif
    }


    word_and_context_list alert_list;       /* should be flagged */
    word_and_context_list stop_list;        /* should be ignored */
    std::atomic<double>  fraction_done = 0; /* a shared memory space */
    aftimer master_timer;

    Phase1::Config   cfg;  // config for the image_processing system

    cfg.fraction_done = &fraction_done;

#ifdef USE_SQLITE
    bool        opt_write_feature_files = true;
    bool        opt_write_sqlite3     = false;
#endif

    /* Startup */
    setvbuf( stdout,0,_IONBF,0);		// don't buffer stdout
    std::vector<std::string> scanner_dirs; // where to look for scanners

    /* Add the default plugin_path */
    add_if_present( scanner_dirs,"/usr/local/lib/bulk_extractor" );
    add_if_present( scanner_dirs,"/usr/lib/bulk_extractor" );

    if ( getenv( "BE_PATH" )) {
        std::vector<std::string> dirs = split( getenv( "BE_PATH" ),':');
        for( std::vector<std::string>::const_iterator it = dirs.begin(); it!=dirs.end(); it++){
            add_if_present( scanner_dirs,*it);
        }
    }

#ifdef _WIN32
    setmode( 1,O_BINARY);		// make stdout binary
#endif

    /* Process options */
    const std::string ALL { "all" };


    /* 2021-09-13 - slg - option processing rewritten to use cxxopts */
    std::string bulk_extractor_help( "bulk_extractor version " PACKAGE_VERSION ": A high-performance flexible digital forensics program." );
    std::string image_name_help( "Name of image to scan (or directory if -R is provided)" );
#ifdef _WIN32
    image_name_help += " (raw devices: C:, \\\\.\\PhysicalDriveN, \\\\.\\X:, \\\\?\\Volume{GUID})";
#endif
#ifdef HAVE_LIBEWF
    image_name_help += " (May be a E01 file )";
#endif
#ifdef HAVE_EXIV2
    bulk_extractor_help += " (Includes EXVI2 Support)";
#endif
#ifdef HAVE_LIBLIGHTGREP
    bulk_extractor_help += " (Includes LightGrep support)";
#endif

    scanner_config   sc;   // config for be20_api
    cxxopts::Options options( "bulk_extractor", bulk_extractor_help.c_str());
    options.set_width( notify_thread::terminal_width( 80 ));
    options.add_options()
    ("image_name", image_name_help.c_str(), cxxopts::value<std::string>())
        ("A,offset_add", "Offset added (in bytes) to feature locations", cxxopts::value<int64_t>()->default_value("0"))
        ("b,banner_file", "Path of file whose contents are prepended to top of all feature files",cxxopts::value<std::string>())
        ("C,context_window", "Size of context window reported in bytes",
         cxxopts::value<int>()->default_value(std::to_string(sc.context_window_default)))
        ("d,debug", "enable debug-level diagnostic logging")
        ("E,enable_exclusive", "disable all scanners except the one specified. Same as -x all -E scanner.", cxxopts::value<std::string>())
        ("e,enable",   "enable a scanner (can be repeated)", cxxopts::value<std::vector<std::string>>())
        ("x,disable",  "disable a scanner (can be repeated)", cxxopts::value<std::vector<std::string>>())
        ("f,find",     "search for a pattern (can be repeated)", cxxopts::value<std::vector<std::string>>())
        ("F,find_file", "read patterns to search from a file (can be repeated)", cxxopts::value<std::vector<std::string>>())
        ("find-case-sensitive", "make -f and -F patterns case-sensitive")
        ("G,pagesize",   "page size in bytes", cxxopts::value<std::string>()->default_value(std::to_string(cfg.opt_pagesize )))
        ("g,marginsize", "margin size in bytes", cxxopts::value<std::string>()->default_value(std::to_string(cfg.opt_marginsize )))
        ("replay-bytes", "maximum retained decoded bytes per forensic path", cxxopts::value<size_t>()->default_value(std::to_string(PrintOptions::DEFAULT_DECODED_BYTES)))
        ("j,threads",    "number of threads", cxxopts::value<int>()->default_value(std::to_string(cfg.num_threads)))
        ("J,no_threads",  "read and process data in the primary thread")
	("M,max_depth",   "max recursion depth", cxxopts::value<int>()->default_value(std::to_string(scanner_config::DEFAULT_MAX_DEPTH)))
	("max_bad_alloc_errors", "max bad allocation errors", cxxopts::value<int>()->default_value(std::to_string(cfg.max_bad_alloc_errors)))
	("max_minute_wait", "maximum number of minutes to wait until all data are read", cxxopts::value<int>()->default_value(std::to_string(60)))
	("log-level", "diagnostic log level: trace, debug, info, warning, error, critical, or off", cxxopts::value<std::string>())
	("log-file", "diagnostic log file (default: <outdir>/bulk_extractor.log)", cxxopts::value<std::string>())
        ("notify_main_thread", "Display notifications in the main thread after phase1 completes. Useful for running with ThreadSanitizer")
        ("notify_async", "Display notifications asynchronously (default)")
	("dedupe-mode", "duplicate processing mode: 0=none, 1=ZIP recursion, 2=legacy (default)", cxxopts::value<unsigned int>()->default_value("2"))
        ("o,outdir",        "output directory [REQUIRED]", cxxopts::value<std::string>())
        ("P,scanner_dir",
         "directories for scanner shared libraries (can be repeated). "
         "Default directories include /usr/local/lib/bulk_extractor, /usr/lib/bulk_extractor "
         "and any directories specified in the BE_PATH environment variable.", cxxopts::value<std::vector<std::string>>())
        ("p,path",          "print the value of <path>[:length][/h][/r] with optional length, hex output, or raw output.", cxxopts::value<std::string>())
        ("q,quit",          "no status or performance output")
        ("r,alert_list",    "file to read alert list from", cxxopts::value<std::string>())
        ("R,recurse",       "treat image file as a directory to recursively explore")
        ("S,set",           "set a name=value option (can be repeated)", cxxopts::value<std::vector<std::string>>())
        ("s,sampling",      "random sampling parameter frac[:passes]", cxxopts::value<std::string>())
        ("V,version",       "Display PACKAGE_VERSION (currently) " PACKAGE_VERSION)
        ("w,stop_list",     "file to read stop list from", cxxopts::value<std::string>())
        ("Y,scan",          "specify <start>[-end] of area on disk to scan", cxxopts::value<std::string>())
        ("z,page_start",    "specify a starting page number", cxxopts::value<int>())
        ("Z,zap",           "wipe the output directory (recursively) before starting")
        ("0,no_notify",     "disable real-time notification")
        ("1,version1",      "version 1.0 notification (console-output)")
        ("H,info_scanners", "report information about each scanner")
        ("h,help",          "print help screen")
        ;

    options.positional_help( "image_name" );
    options.parse_positional( "image_name" );
    const auto is_numeric_debug_mask = [](std::string_view argument) {
        std::string_view value;
        if (argument.rfind("-d", 0) == 0 && argument.size() > 2) {
            value = argument.substr(2);
        } else if (argument.rfind("--debug=", 0) == 0) {
            value = argument.substr(std::string_view("--debug=").size());
        }
        return !value.empty() && value.find_first_not_of("0123456789") == std::string_view::npos;
    };
    for (int arg = 1; arg < argc; arg++) {
        const std::string_view argument(argv[arg]);
        if (is_numeric_debug_mask(argument) || argument == "-D") {
            cerr << "error: numeric debug masks and -D have been retired; "
                 << "use -d for debug logging and -x/-e for scanner selection.\n\n"
                 << options.help() << std::endl;
            return 1;
        }
    }

    cxxopts::ParseResult result;
    try {
        result = options.parse( argc, argv);
    } catch (const cxxopts::OptionException &e) {
        cerr << "error: " << e.what() << "\n\n" << options.help() << std::endl;
        return 1;
    }
    const bool debug_requested = result.count("debug") != 0;

    sc.offset_add  = result["offset_add"].as<int64_t>();
    sc.context_window_default = result["context_window"].as<int>();
    const int max_minute_wait = result["max_minute_wait"].as<int>();
    if (max_minute_wait <= 0) {
        throw std::runtime_error("--max_minute_wait must be positive");
    }
    cfg.max_wait_time = static_cast<time_t>(max_minute_wait) * 60;

    try {
        sc.banner_file = result["banner_file"].as<std::string>();
    } catch ( cxxopts::option_has_no_value_exception &e ) { }
    sc.set_find_case_sensitive(result.count("find-case-sensitive") != 0);

    try {
        for ( const auto &name : result["disable"].as<std::vector<std::string>>() ) {
            sc.push_scanner_command( name, scanner_config::scanner_command::DISABLE);
        }
    } catch ( cxxopts::option_has_no_value_exception &e ) { }

    if ( result.count( "enable_exclusive" )) {
        sc.push_scanner_command( scanner_config::scanner_command::ALL_SCANNERS, scanner_config::scanner_command::DISABLE);
        sc.push_scanner_command( result["enable_exclusive"].as<std::string>(), scanner_config::scanner_command::ENABLE);
    }

    try {
        for ( const auto &name : result["enable"].as<std::vector<std::string>>() ) {
            sc.push_scanner_command( name, scanner_config::scanner_command::ENABLE);
        }
    } catch ( cxxopts::option_has_no_value_exception &e ) { }

    cfg.opt_pagesize   = scaled_stoi64( result["pagesize"].as<std::string>());
    cfg.opt_marginsize = scaled_stoi64( result["marginsize"].as<std::string>());

    /*** SET THREADING OPTIONS ***/
    if ( result.count("threads")>0 && result.count("no_threads") >0) {
        throw std::runtime_error("--threads and --no_threads conflict");
    }

    try {
        cfg.num_threads    = result["threads"].as<int>();
    }  catch ( cxxopts::option_has_no_value_exception &e ) {
        cfg.num_threads = 0;
    }

    if ( result.count("no_threads")) {
        cfg.num_threads = 0;
    }
    /***/

    sc.max_depth             = result["max_depth"].as<int>();
    cfg.max_bad_alloc_errors = result["max_bad_alloc_errors"].as<int>();

    try {
        for ( const auto &it : result["scanner_dir"].as<std::vector<std::string>>() ) {
            scanner_dirs.push_back( it);
        }
    } catch ( cxxopts::option_has_no_value_exception &e ) { }


    cfg.opt_quiet = result.count( "quiet" );
    try {
        alert_list.readfile( result["alert_list"].as<std::string>() );
    } catch ( cxxopts::option_has_no_value_exception &e ) { }

    cfg.opt_recurse = result.count( "recurse" );

    try {
        for ( const auto &it : result["set"].as<std::vector<std::string>>() ) {
            std::vector<std::string> kv = split( it,'=');
            if ( kv.size()!=2) {
                cerr << "Invalid -S paramter: '" << it << "' must be key=value format" << std::endl ;
                return -1;
            }
            sc.set_config(kv[0], kv[1]);
        }
    } catch ( cxxopts::option_has_no_value_exception &e ) { }


    try {
        cfg.set_sampling_parameters( result["sampling"].as<std::string>());
    } catch ( cxxopts::option_has_no_value_exception &e ) { }

    if ( result.count( "version" )) { cout << "bulk_extractor " << PACKAGE_VERSION << std::endl; return 0; }
    if ( result.count( "stop_list" )) stop_list.readfile( result["stop_list"].as<std::string>());
    try {
        std::string optargs = result["scan"].as<std::string>();
        size_t dash = optargs.find( '-');
        if ( dash==std::string::npos){
            cfg.opt_scan_start = stoi64( optargs);
        } else {
            cfg.opt_scan_start = scaled_stoi64( optargs.substr( 0,dash));
            cfg.opt_scan_end   = scaled_stoi64( optargs.substr( dash+1));
        }
    } catch ( cxxopts::option_has_no_value_exception &e ) { }


    try {
        cfg.opt_page_start = result["page_start"].as<int>();
    } catch ( cxxopts::option_has_no_value_exception &e ) { }

    cfg.opt_notify_main_thread = result.count( "notify_main_thread" );
    cfg.opt_notification       = ( result.count( "no_notify" )==0);
    cfg.opt_legacy             = result.count( "version1" );

    const unsigned int dedupe_mode = result["dedupe-mode"].as<unsigned int>();
    if (dedupe_mode > static_cast<unsigned int>(scanner_config::dedupe_mode_t::LEGACY)) {
        throw std::runtime_error("--dedupe-mode must be 0, 1, or 2");
    }
    sc.dedupe_mode = static_cast<scanner_config::dedupe_mode_t>(dedupe_mode);

    if (cfg.opt_notify_main_thread && (result.count("notify_async")>0)){
        throw std::runtime_error("--notify_main_thread and --notify_async conflict");
    }

    /* Legacy mode if stdout is not a tty */
#ifdef HAVE_ISATTY
    if ( !isatty( 1)){
        cfg.opt_legacy = true;
    }
#endif

    /* Create a configuration that will be used to initialize the scanners */
    /* Make individual configuration options appear on the command line interface. */
    sc.get_global_config( "notify_rate", &cfg.opt_notify_rate, "seconds between notification updates" );
    sc.get_global_config( "debug_histogram_malloc_fail_frequency",
                         &AtomicUnicodeHistogram::debug_histogram_malloc_fail_frequency,
                         "Set >0 to make histogram maker fail with memory allocations" );
    sc.get_global_config( "hash_alg",&be_hash_name,"Specifies hash algorithm to be used for all hash calculations" );
    //sc.get_global_config( "write_feature_files",&opt_write_feature_files,"Write features to flat files" );
    //sc.get_global_config( "write_feature_sqlite3",&opt_write_sqlite3,"Write feature files to report.sqlite3" );
    sc.get_global_config( "report_read_errors",&cfg.opt_report_read_errors,"Report read errors" );

    /* If we are getting help or info scanners, make a fake scanner set with new output directory,
     * then apply the scanner commands so we can get the feature recorders created...
     */
    if ( result.count( "help" ) || result.count( "info_scanners" )) {
        struct feature_recorder_set::flags_t f;
        scanner_set ss( sc, f, nullptr);     // make a scanner_set but with no XML writer. We will create it below
        ss.add_scanners( scanners_builtin);
        for (const auto &scanner_dir : scanner_dirs) ss.add_scanner_directory(scanner_dir);
        ss.apply_scanner_commands();

        if ( result.count( "help" )) {     // -h
            cout << options.help() << std::endl;
#ifdef _WIN32
            cout << "Windows raw devices: C:, \\\\.\\PhysicalDriveN, \\\\.\\X:, \\\\?\\Volume{GUID}" << std::endl;
#endif
            cout << "Global config options: " << std::endl << ss.get_help() << std::endl;
            ss.info_scanners( cout, false, true, 'e', 'x');
            return 1;
        } else {                        // -H
            ss.info_scanners( cout, true, true, 'e', 'x');
            return 2;
        }
    }

    try {
        sc.input_fname = result["image_name"].as<std::string>();
    } catch ( cxxopts::option_has_no_value_exception &e ) {
        if ( cfg.opt_recurse ) {
            cerr << "filedir not provided" << std::endl ;
        } else {
            cerr << "imagefile not provided" << std::endl ;
        }
        cout << options.help() << std::endl;
        return 3;
    }

#ifdef _WIN32
    const std::string input_name = sc.input_fname.string();
    if (!cfg.opt_recurse && is_windows_drive_root(input_name)) {
        cerr << "error: " << sc.input_fname << " is a drive root; specify the scan type explicitly:" << std::endl;
        cerr << "       files:      bulk_extractor -R -o output " << sc.input_fname << std::endl;
        cerr << "       raw volume: bulk_extractor -o output " << input_name.substr(0, 2)
             << " (or \\\\.\\" << input_name.substr(0, 2) << ")" << std::endl;
        cerr << "       physical disk: bulk_extractor -o output \\\\.\\PhysicalDriveN" << std::endl;
        return 7;
    }
#endif


    /* Add the find patterns to the scanner set */
    try {
        for ( const auto &it : result["find"].as<std::vector<std::string>>() ) {
            sc.add_find_pattern( it );
        }
    } catch ( cxxopts::option_has_no_value_exception &e ) { }

    try {
        /* For each 'find_file' option, add its path to the scanner config */
        for ( const auto &it : result["find_file"].as<std::vector<std::string>>() ) {
            sc.add_find_path( it );
        }
    } catch ( cxxopts::option_has_no_value_exception &e ) { }


    if ( result.count( "path" ) == 0 ){
        /* Code that runs if we are not using the path printer */

        try {
            sc.outdir                = result["outdir"].as<std::string>();
        } catch ( cxxopts::option_has_no_value_exception &e ) {
            cerr << "error: -o outdir must be specified" << std::endl ;
            cout << options.help() << std::endl;
            return 4;
        }

        /* The zap option wipes the contents of a directory, useful for debugging */
        if ( result.count( "zap" ) && std::filesystem::is_directory( sc.outdir )) {
            std::error_code error;
            std::vector<std::filesystem::path> entries;
            for (std::filesystem::directory_iterator it(sc.outdir, error), end; it != end; it.increment(error)) {
                if (error) {
                    cerr << "error reading " << sc.outdir << ": " << error.message() << std::endl;
                    return 7;
                }
                entries.push_back(it->path());
            }
            for (const auto &entry : entries) {
                cout << "erasing " << entry.string() << std::endl;
                std::filesystem::remove_all(entry, error);
                if (error) {
                    cerr << "error erasing " << entry << ": " << error.message() << std::endl;
                    return 7;
                }
            }
        }
	if (std::filesystem::exists( sc.outdir ) == false ){
	  cout << "mkdir " << sc.outdir << std::endl ;
	  std::filesystem::create_directory( sc.outdir);
	}

        std::optional<std::string> command_line_log_level;
        std::optional<std::filesystem::path> command_line_log_file;
        try {
            command_line_log_level = result["log-level"].as<std::string>();
        } catch (const cxxopts::option_has_no_value_exception &) { }
        try {
            command_line_log_file = result["log-file"].as<std::string>();
        } catch (const cxxopts::option_has_no_value_exception &) { }
        try {
            const auto log_level = bulk_extractor::logging::resolve_level(
                command_line_log_level, std::getenv("LOG_LEVEL"), debug_requested);
            bulk_extractor::logging::initialize(sc.outdir, command_line_log_file, log_level);
            bulk_extractor::logging::write(bulk_extractor::logging::level::info, "main",
                                           "diagnostic logging initialized");
            bulk_extractor::logging::write(bulk_extractor::logging::level::debug, "main",
                                           "diagnostic level is " + std::string(bulk_extractor::logging::level_name(log_level)));
        } catch (const std::exception &error) {
            cerr << "error: " << error.what() << std::endl;
            return 8;
        }
    }
    logging_shutdown logging_cleanup;

    /* Load all the scanners and enable the ones we care about.  This
     * happens because:
     * - We need the scanners to generate the help message.
     * - We need the scanners for path printing.
     * - We need the scanners for scanning.
     */

    struct feature_recorder_set::flags_t f;
    scanner_set ss( sc, f, nullptr);     // make a scanner_set but with no XML writer. We will create it below
    if (alert_list.size() > 0) {
        ss.set_alert_list(&alert_list);
    }
    ss.set_stop_list(&stop_list);
    ss.add_scanners( scanners_builtin );
    for (const auto &scanner_dir : scanner_dirs) ss.add_scanner_directory(scanner_dir);

    /* Applying the scanner commands will create the alert recorder. */
    try {
        ss.apply_scanner_commands();
    }
    catch ( const scanner_set::NoSuchScanner &e ) {
        cerr << "no such scanner: " << e.what() << std::endl ;
        return 5;
    }


    /* Give an error if a find list was specified
     * but no scanner that uses the find list is enabled.
     */

    if ( sc.find_opts_empty() == false
         && ss.is_find_scanner_enabled() == false ) {
        throw std::runtime_error( "find words are specified with -F but no find scanner is enabled.");
    }

    if ( result.count( "path" ) == 0 ){
        /* We are not running the path printer. See if we are restarting. */

        if ( std::filesystem::exists( sc.outdir/"report.xml" )){
            /* We are restarting! */
            bulk_extractor_restarter r(sc, cfg);
            const auto restart = r.restart();
            if (!cfg.opt_quiet) {
                cerr << "Restarting: skipped " << restart.skipped_pages
                     << " page" << (restart.skipped_pages == 1 ? "" : "s")
                     << " recorded before the crash; archived report as "
                     << restart.archived_report << std::endl;
            }
        }
    }

    std::unique_ptr<image_process> p;
    try {
        p = image_process::open( sc.input_fname, cfg.opt_recurse, cfg.opt_pagesize, cfg.opt_marginsize );
    }
    catch (image_process::FoundDiskImage &e) {
        cerr << "error: file " << e.what() << " is in directory " << sc.input_fname << std::endl;
        cerr << "       The -R option is not for reading a directory of EnCase files" << std::endl;
        cerr << "       or a directory of disk image parts. Please process these" << std::endl;
        cerr << "       as a single disk image. If you need to process these files" << std::endl;
        cerr << "       then place them in a sub directory of " << sc.input_fname << std::endl;
        return 6;
    }
    catch (image_process::IsADirectory &e) {
        std::cerr << "error: " << e.what() << " is a directory but -R (opt_recurse) not set" << std::endl;
        return 7;
    };

    /* are we supposed to run the path printer? If so, we can use cout_, since the notify stream won't be running. */
    if ( result.count( "path" ) ) {
        std::string opt_path = result["path"].as<std::string>();
        if (p->margin > std::numeric_limits<size_t>::max() - p->pagesize) {
            throw std::invalid_argument("Path replay page size plus margin is too large");
        }
        path_printer pp(ss, p.get(), cout, p->pagesize + p->margin, result["replay-bytes"].as<size_t>());
        if ( opt_path=="-http" || opt_path=="--http" ){
            pp.process_http( std::cin);
        } else if ( opt_path=="-i" || opt_path=="-" ){
            pp.process_interactive( std::cin);
        } else {
            pp.process_path( opt_path);
        }
	return 0;
    }

    /* Open the image file ( or the device) now.
     * We use *p because we don't know which subclass we will be getting.
     */

    /* Strangely, if we make xreport a stack variable, we fail */
    dfxml_writer *xreport = new dfxml_writer( sc.outdir / Phase1::REPORT_FILENAME, false ); // do not make DTD
    ss.set_dfxml_writer( xreport );
    /* Start the clock */
    master_timer.start();

    Phase1 phase1( cfg, *p, ss, cout);

    /* Validate the args */
    validate_path( sc.input_fname );

    /* Create the DFXML file in the report directory.
     * If we are restarting, the dfxml file was renamed.
     */

    /* Determine the feature files that will be used from the scanners that were enabled */
    auto feature_file_names = ss.feature_file_list();
#if 0
    uint32_t flags = 0;
    if ( stop_list.size()>0)        flags |= feature_recorder_set::CREATE_STOP_LIST_RECORDERS;
    if ( opt_write_sqlite3)         flags |= feature_recorder_set::ENABLE_SQLITE3_RECORDERS;
    if ( !opt_write_feature_files)  flags |= feature_recorder_set::DISABLE_FILE_RECORDERS;
#endif

    /* provide documentation to the user; the DFXML information comes from elsewhere */
    if ( !cfg.opt_quiet){
        cout << "bulk_extractor version: " << PACKAGE_VERSION << std::endl ;
#ifndef HAVE_OPTIMIZATION_O3
        cerr << "WARNING: built without -O3 optimization; performance may be reduced." << std::endl;
#endif
        cout << "Input file: " << sc.input_fname << std::endl ;
        cout << "Output directory: " << sc.outdir << std::endl ;
        cout << "Disk Size: " << p->image_size() << std::endl ;
        cout << "Scanners: ";
        for ( auto const &it : ss.get_enabled_scanners()){
            cout << it << " ";
        }
        cout << std::endl ;

        if ( cfg.num_threads>0){
            cout << "Threads: " << cfg.num_threads << std::endl ;
        } else {
            cout << "Threading Disabled" << std::endl ;
        }
    }

    /*** PHASE 1 --- Run on the input image */
    std::stringstream notify_stream;
    notify_thread notify(cfg.opt_notify_main_thread ? notify_stream : cout, ss, cfg, master_timer, &fraction_done);
    notify.phase = BE_PHASE_1;

#ifdef USE_SQLITE3
    if ( fs.flag_set( feature_recorder_set::ENABLE_SQLITE3_RECORDERS )) {
        fs.db_transaction_begin();
    }
#endif
    /* Go multi-threaded if requested */
    if ( cfg.num_threads > 0){
        cout << "going multi-threaded...( " << cfg.num_threads << " )" << std::endl ;
        ss.launch_workers( cfg.num_threads);
    } else {
        cout << "running single-threaded (DEBUG)..." << std::endl ;
    }

    phase1.dfxml_write_create( original_argc, original_argv);
    xreport->xmlout( "provided_filename", sc.input_fname ); // save this information
    xreport->add_timestamp( "phase1 start" );

    if ( cfg.opt_notification) {
        notify.start_notify_thread();
    }

    try {
        ss.phase_scan();
        phase1.phase1_run();
        ss.join();                          // wait for threads to come together
    }
    catch ( const feature_recorder::DiskWriteError &e ) {
        notify.stop();
        notify.join();
        ss.cleanup();                    // Do not generate histograms after a failed write.
        delete xreport;
        cerr << "Disk write error during Phase 1 ( scanning). Disk is probably full." << std::endl
             << "Remove extra files and restart bulk_extractor with the exact same command line to continue." << std::endl;
        // do not call ss.shutdown() to avoid writing out histograms
        return 6;
    }
    catch (const Phase1::ThreadWaitTimeout &e) {
        notify.stop();
        try {
            xreport->xmlout("debug:exception", e.what(),
                            Formatter() << "name='thread_wait_timeout' maximum_wait_seconds='"
                                        << e.maximum_wait << "'", true);
        }
        catch (const std::exception &) {
        }
        cerr << "Timed out after " << e.maximum_wait / 60
             << " minute(s) waiting for scanner threads; terminating." << std::endl;
        cerr.flush();
        std::_Exit(8);
    }

#ifdef USE_SQLITE3
    if ( fs.flag_set( feature_recorder_set::ENABLE_SQLITE3_RECORDERS )) {
        fs.db_transaction_commit();
    }
#endif
    xreport->push("report", "xmlns='https://github.com/simsong/bulk_extractor'");
    xreport->add_timestamp( "phase1 end" );
    if ( phase1.image_hash.size() > 0 ){
        cout << "Hash of Disk Image: " << phase1.image_hash << std::endl ;
    }

    /*** PHASE 2 --- Shutdown ***/
    notify.stop();
    notify.join();
    if ( cfg.opt_notify_main_thread) {
        cout << notify_stream.str();
    }
    if ( !cfg.opt_quiet) cout << "Phase 2. Shutting down scanners" << std::endl ;
    xreport->add_timestamp( "phase2 start" );
    try {
        cout << "Computing final histograms and shutting down..." << std::endl ;
        ss.shutdown();
    }
    catch ( const feature_recorder::DiskWriteError &e ) {
        try {
            xreport->pop("report");
            xreport->pop("dfxml");
            xreport->close();
        }
        catch (const std::exception &) {
        }
        cerr << "Disk write error during Phase 2 ( histogram making). Disk is probably full." << std::endl
                  << "Remove extra files and restart bulk_extractor with the exact same command line to continue." << std::endl;
        return 7;
    }

    if (ss.get_tasks_queued() != 0) {
        cerr << "ss.get_tasks_queued() = " << ss.get_tasks_queued() << std::endl;
        throw std::runtime_error("ss.shutdown() returned but tasks are still queued.");
    }

    xreport->add_timestamp( "phase2 end" );
    master_timer.stop();

    /*** PHASE 3 ---  report and then print final usage information ***/
    if ( !cfg.opt_quiet) cout << "Phase 3. Generating stats and printing final usage information" << std::endl;
    xreport->xmlout( "total_bytes",phase1.total_bytes);
    xreport->xmlout( "elapsed_seconds",master_timer.elapsed_seconds());
    xreport->xmlout( "max_depth_seen",ss.get_max_depth_seen());
    xreport->xmlout( "dup_bytes_encountered",ss.get_dup_bytes_encountered());
    xreport->xmlout( "duplicate_sbufs_bypassed",ss.get_duplicate_sbufs_bypassed());
    xreport->xmlout( "sbufs_created", sbuf_t::sbuf_total);
    xreport->xmlout( "sbufs_unaccounted", sbuf_t::sbuf_count);
    xreport->xmlout( "producer_timer_ns", ss.producer_wait_ns() );
    xreport->xmlout( "consumer_wait_ns", ss.consumer_wait_ns() );
    xreport->xmlout( "consumer_wait_ns_per_worker", ss.consumer_wait_ns_per_worker() );
    ss.dump_scanner_stats();
    ss.dump_name_count_stats();
    xreport->pop( "report" );
    xreport->add_rusage();

    if ( cfg.opt_quiet==0){
        float mb_per_sec = ( phase1.total_bytes / 1000000.0) / master_timer.elapsed_seconds();

        cout << "All Threads Finished!" << std::endl ;
        cout.precision( 4 );
        cout << "Elapsed time: "        << master_timer.elapsed_seconds()     << " sec." << std::endl
             << "Total MB processed: "  << int( phase1.total_bytes / 1000000) << std::endl
             << "Overall performance: " << mb_per_sec << " MBytes/sec ";
        if ( cfg.num_threads>0){
            cout << mb_per_sec/cfg.num_threads << " (MBytes/sec/thread)" << std::endl ;
        }
        cout << "sbufs created:   " << sbuf_t::sbuf_total << std::endl;
        cout << "sbufs unaccounted: " << sbuf_t::sbuf_count;
        if (sbuf_t::sbuf_count != 0 ) {
            cout << " ( should be 0) ";
        }
        cout << std::endl;
        cout << "Time producer spent waiting for scanners to process data:        "
             << ss.producer_wait_text()
             << " (" << ns_to_sec(ss.producer_wait_ns()) << " seconds)"
             << std::endl;
        cout << "Time consumer scanners spent waiting for data from producer:     "
             << aftimer::hms_ns_str(ss.consumer_wait_ns())
             << " (" << ns_to_sec(ss.consumer_wait_ns()) << " seconds)"
             << std::endl;
        cout << "Average time each consumer spent waiting for data from producer: "
             << aftimer::hms_ns_str(ss.consumer_wait_ns_per_worker())
             << " (" << ns_to_sec(ss.consumer_wait_ns_per_worker()) << " seconds)"
             << std::endl;

        if (ss.producer_wait_ns() > ss.consumer_wait_ns_per_worker()){
            cout << "*** More time spent waiting for workers. You need a faster CPU or more cores for improved performance." << std::endl;
        } else {
            cout << "*** More time spent waiting for reader. You need faster I/O for improved performance." << std::endl;
        }
    }

    try {
        feature_recorder &fr = ss.named_feature_recorder( "email" );
        cout << "Total " << fr.name << " features found: " << fr.features_written << std::endl;
    }
    catch ( const feature_recorder_set::NoSuchFeatureRecorder &e ) {
        cout << "Did not scan for email addresses." << std::endl;
    }

    if (start_sbuf_count != sbuf_t::sbuf_count) {
        cerr << "WARNING: sbuf_t leak detected. Initial sbuf_t.sbuf_count="
             << start_sbuf_count << "  end sbuf_count=" << sbuf_t::sbuf_count << std::endl;
        ss.log( Formatter() << "WARNING: sbuf_t leak detected: initial count="
                << start_sbuf_count << " final count=" << sbuf_t::sbuf_count );
        if (sbuf_t::debug_leak) {
            for (auto const &it : sbuf_t::sbuf_alloced) {
                cerr << it << std::endl;
                cerr << "   " << *it << std::endl;
            }
        } else {
            cerr << "Leaked sbuf. set DEBUG_SBUF_ALLOC=1 or DEBUG_SBUF_LEAK=1 to diagnose" << std::endl;
        }
    }

    xreport->pop( "dfxml" );			// bulk_extractor
    xreport->close();

    /* Cleanup */

    delete xreport;                     // no longer needed
    xreport=nullptr;                    // and zero it out.

    muntrace();
    return( 0 );
}
