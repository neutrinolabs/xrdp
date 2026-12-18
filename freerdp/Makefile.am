AM_CPPFLAGS = \
  -DXRDP_CFG_PATH=\"${sysconfdir}/${sysconfsubdir}\" \
  -DXRDP_SBIN_PATH=\"${sbindir}\" \
  -DXRDP_SHARE_PATH=\"${datadir}/xrdp\" \
  -DXRDP_PID_PATH=\"${localstatedir}/run\" \
  -I$(top_srcdir)/common \
  $(LIBFREERDP_CFLAGS)

module_LTLIBRARIES = \
  libxrdpfreerdp.la

libxrdpfreerdp_la_SOURCES = \
  xrdp-freerdp.c \
  xrdp-freerdp.h

libxrdpfreerdp_la_LIBADD = \
  $(top_builddir)/common/libcommon.la \
  $(LIBFREERDP_LIBS)

libxrdpfreerdp_la_LDFLAGS = -avoid-version -module
