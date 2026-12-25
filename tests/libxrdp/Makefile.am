AM_CPPFLAGS = \
  $(OPENSSL_CFLAGS) \
  -DTEST_DATA_DIR=\"$(abs_srcdir)\" \
  -I$(top_builddir) \
  -I$(top_srcdir)/libxrdp \
  -I$(top_srcdir)/common

LOG_DRIVER = env AM_TAP_AWK='$(AWK)' $(SHELL) \
                  $(top_srcdir)/tap-driver.sh

PACKAGE_STRING = "libxrdp"

EXTRA_DIST = \
    test_rdpemt_cert.pem \
    test_rdpemt_key.pem

TESTS = test_libxrdp
check_PROGRAMS = test_libxrdp

test_libxrdp_SOURCES = \
    test_libxrdp.h \
    test_libxrdp_main.c \
    test_libxrdp_process_monitor_stream.c \
    test_xrdp_sec_process_mcs_data.c \
    test_xrdp_sec_process_mcs_data_channels.c \
    test_xrdp_sec_process_mcs_data_monitors.c \
    test_xrdp_channel.c \
    test_xrdp_orders.c \
    test_xrdp_multitransport.c \
    test_xrdp_rdpeudp.c \
    test_xrdp_rdpeudp_conn.c \
    test_xrdp_rdpemt.c \
    test_xrdp_soft_sync.c

test_libxrdp_CFLAGS = \
    @CHECK_CFLAGS@

test_libxrdp_LDADD = \
    $(top_builddir)/common/libcommon.la \
    $(top_builddir)/libxrdp/libxrdp.la \
    $(OPENSSL_LIBS) \
    @CHECK_LIBS@
