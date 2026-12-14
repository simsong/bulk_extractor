BE20_API_DIR= be20_api
include Makefile.auto_defs
include be20_api/Makefile.defs
DFXML_SRC_DIR=be20_api/dfxml_cpp/src/
include be20_api/dfxml_cpp/src/Makefile.defs

# $(BE20_API_EXTRA_DIST)
EXTRA_DIST = .gitignore scan_headers.flex scan_httpheader_lg.cpp $(AUTO_EXTRA_DIST) $(AUTO_TESTS_DIST) \
	$(BE20_API_EXTRA_DIST) \
	third_party/spdlog \
	third_party/lzfse/LICENSE \
	be20_api/tests/unilang.htm \
	be20_api/tests/unilang8.htm

ETAGS = etags-emacs

# So that relative imports from be20_api work
AM_CPPFLAGS = @RE2_CFLAGS@ -I$(top_srcdir)/src/be20_api -I$(top_srcdir)/src/be20_api/utfcpp/source -isystem $(top_srcdir)/src/third_party/spdlog

noinst_LIBRARIES = libbe20.a
libbe20_a_SOURCES = $(BE20_API_SRC) $(DFXML_READER) $(DFXML_WRITER) bulk_extractor_logging.cpp bulk_extractor_logging.h

check_LTLIBRARIES = scan_test_plugin.la
scan_test_plugin_la_SOURCES = test_plugin.cpp
scan_test_plugin_la_LDFLAGS = -module -avoid-version -rpath $(abs_builddir)/.libs

bulk_extractor_LDADD = libbe20.a @RE2_LIBS@
test_be_LDADD = libbe20.a @RE2_LIBS@
test_be_CPPFLAGS = $(AM_CPPFLAGS) -DTEST_PLUGIN_DIR=\"$(abs_builddir)/.libs\" -DTEST_RAR_UNPACK -DTEST_TOP_SRCDIR=\"$(abs_top_srcdir)\"
test_be20_api_LDADD = libbe20.a @RE2_LIBS@
test_thread_safety_LDADD = libbe20.a @RE2_LIBS@
test_pcap_fake_CPPFLAGS = $(AM_CPPFLAGS) -DPCAP_FAKE_TEST

AUTOMAKE_OPTIONS = subdir-objects

bin_PROGRAMS   = bulk_extractor
check_PROGRAMS = test_be test_be20_api test_dfxml test_pcap_fake
if THREAD_SANITIZER_ENABLED
noinst_PROGRAMS = test_thread_safety
endif
TESTS = $(check_PROGRAMS)

CLEANFILES     = scan_accts.cpp scan_base16.cpp scan_email.cpp scan_gps.cpp scan_vehicle.cpp \
	config.h *.d *~

# bring in defs from two included projects
# note: don't be clever and use the $variable on the Include line. it doesn't work

TSK3INCS = \
	tsk3_fatdirs.h\
	tsk3/auto/tsk_auto.h\
	tsk3/base/tsk_base.h\
	tsk3/base/tsk_os.h\
	tsk3/fs/tsk_fatfs.h\
	tsk3/fs/tsk_fs.h\
	tsk3/fs/tsk_ntfs.h\
	tsk3/hashdb/tsk_hashdb.h\
	tsk3/img/tsk_img.h\
	tsk3/libtsk.h\
	tsk3/tsk_incs.h\
	tsk3/vs/tsk_vs.h

# These scanners are based on GNUflex
flex_scanners = \
	sbuf_flex_scanner.h \
	scan_base16.flex \
	scan_accts.flex \
	scan_email.flex scan_email.h \
	scan_gps.flex \
	scan_vehicle.flex

# This is gross. Sorry!
scan_base16.o: sbuf_flex_scanner.h
scan_accts.o: sbuf_flex_scanner.h
scan_email.o: sbuf_flex_scanner.h
scan_gps.o: sbuf_flex_scanner.h
scan_vehicle.o: sbuf_flex_scanner.h

# These scanners are based on Lightbox Technology's lightgrep
lightgrep_scanners = \
	pattern_scanner.cpp pattern_scanner.h \
	pattern_scanner_utils.cpp pattern_scanner_utils.h \
	scan_lightgrep.cpp \
	scan_accts_lg.cpp \
	scan_email_lg.cpp \
	scan_gps_lg.cpp

# Apple's reference LZFSE decoder, used by scan_decmpfs and scan_lzfse (third_party/lzfse/VENDORED.md)
lzfse_decoder = \
	lzfse_decoder.c lzfse_decoder.h \
	third_party/lzfse/lzfse.h \
	third_party/lzfse/lzfse_decode_base.c \
	third_party/lzfse/lzfse_fse.c \
	third_party/lzfse/lzfse_fse.h \
	third_party/lzfse/lzfse_internal.h \
	third_party/lzfse/lzfse_tunables.h \
	third_party/lzfse/lzvn_decode_base.c \
	third_party/lzfse/lzvn_decode_base.h

# scanners_builtin are the scanners that are compiled into the binary

scanners_builtin = \
	bulk_extractor_scanners.cpp \
	scan_aes.cpp scan_aes.h \
	scan_base64.cpp scan_base64.h \
	scan_ccns2.cpp scan_ccns2.h \
	scan_decmpfs.cpp scan_decmpfs.h \
	scan_elf.cpp \
	scan_evtx.cpp \
	scan_exif.cpp scan_exif.h exif_reader.cpp exif_reader.h exif_entry.h exif_entry.cpp jpeg_validator.h \
	scan_exiv2.cpp \
	scan_facebook.cpp \
	scan_find.cpp \
	scan_gzip.cpp \
	scan_hiberfile.cpp pyxpress.c pyxpress.h \
	scan_httplogs.cpp \
	scan_json.cpp \
	scan_kml.cpp \
	scan_lzfse.cpp $(lzfse_decoder) \
	scan_msxml.cpp scan_msxml.h \
	scan_net.cpp scan_net.h \
	scan_ntfsindx.cpp \
	scan_ntfslogfile.cpp \
	scan_ntfsmft.cpp \
	scan_ntfsusn.cpp \
	scan_outlook.cpp scan_outlook.h \
	scan_pdf.cpp scan_pdf.h \
	scan_rar.cpp \
	scan_rtti.cpp \
	scan_sqlite.cpp \
	scan_utmp.cpp \
	scan_vcard.cpp scan_vcard.h \
	scan_vin.cpp scan_vin.h \
	scan_windirs.cpp \
	scan_winlnk.cpp \
	scan_winpe.cpp \
	scan_winprefetch.cpp \
	scan_wordlist.cpp scan_wordlist.h \
	scan_xor.cpp \
	scan_zip.cpp scan_zip.h \
	pcap_writer.cpp \
	pcap_writer.h

if FLEXSCANNERS_ENABLED
  scanners_builtin += $(flex_scanners)
endif

if LIGHTGREP_ENABLED
  scanners_builtin += $(lightgrep_scanners)
endif

if RAR_ENABLED
  scanners_builtin += $(AUTO_RAR_FILES)
else
check-local:
	@echo "WARNING: RAR support is disabled; RAR tests were not built or run."
endif

bulk_extractor_parts = \
        $(TSK3INCS)  \
	bulk_extractor_restarter.h \
	bulk_extractor_scanners.h \
	base64_forensic.cpp \
	base64_forensic.h \
	bulk_extractor.cpp \
	bulk_extractor.h \
	cxxopts.hpp \
	image_process.cpp \
	image_process.h \
	notify_thread.cpp \
	notify_thread.h \
	phase1.h \
	phase1.cpp \
	sbuf_decompress.cpp \
	sbuf_decompress.h

bulk_extractor_SOURCES = $(bulk_extractor_parts) $(scanners_builtin) main.cpp
test_be_SOURCES = $(bulk_extractor_parts) $(scanners_builtin) \
	$(BE20_API_DIR)/catch.hpp test_be.h test_be1.cpp test_be2.cpp test_be3.cpp

test_be20_api_SOURCES = \
	$(BE20_API_DIR)/catch.hpp \
	$(BE20_API_DIR)/test_be20_api.cpp \
	$(BE20_API_DIR)/test_be20_threadpool.cpp \
	$(BE20_API_TEST_SRC)

test_thread_safety_SOURCES = \
	$(BE20_API_DIR)/catch.hpp \
	$(BE20_API_DIR)/test_thread_safety.cpp

if THREAD_SANITIZER_ENABLED
check-tsan-thread-safety: test_thread_safety
	./test_thread_safety
else
check-tsan-thread-safety:
	@echo "ThreadSanitizer is disabled; configure with --enable-thread-sanitizer."
	@false
endif

test_dfxml_SOURCES = \
	test_dfxml.cpp \
	$(BE20_API_DIR)/catch.hpp \
	$(DFXML_READER) \
	$(DFXML_WRITER)

test_pcap_fake_SOURCES = \
	$(BE20_API_DIR)/test_pcap_fake.cpp \
	$(BE20_API_DIR)/pcap_fake.cpp

runs.txt: test_be tests/run_each.sh
	bash tests/run_each.sh > runs.txt 2>&1

#lib: libbulkextractor.so

#libbulkextractor.so: $(bulk_extractorlib_OBJECTS)
#	$(CXX) -shared -fPIC -o $@ $(LDFLAGS) $(bulk_extractorlib_OBJECTS) $(LIBS)

#unitest$(EXEEXT): unicode_escape.cpp
#	$(CXX) -DSTANDALONE -o unitest$(EXEEXT) -g unicode_escape.cpp  $(CPPFLAGS) $(CXXFLAGS) -I..

#
# Rule to compile .flex into a .o
# FreeBSD NOTE: flex does not support -R and -o does not work properly
# | sed "s/static int yy_get_next_buffer/static int XXyy_get_next_buffer/"
#

SUFFIXES = .flex
FLEX_CXXFLAGS=-Wno-shadow -Wno-effc++ -Wno-redundant-decls -Wno-missing-noreturn -Wno-misleading-indentation
.flex.o:
	@echo "  FLEX-CXX" $@
	@$(LEX) -R -t $<  | sed "s/register //" > `basename $@ .o`.cpp
	@$(CXX) $(CPPFLAGS) $(AM_CPPFLAGS) $(CXXFLAGS) $(FLEX_CXXFLAGS) \
		-I${top_srcdir} -I${srcdir} -I.. -I../../_build -c `basename $@ .o`.cpp
