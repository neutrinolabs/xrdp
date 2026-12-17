#ifndef TEST_LIBXRDP_H
#define TEST_LIBXRDP_H

#include <check.h>

Suite *make_suite_test_xrdp_sec_process_mcs_data_monitors(void);
Suite *make_suite_test_monitor_processing(void);
Suite *make_suite_test_xrdp_sec_process_mcs_data_channels(void);
Suite *make_suite_test_xrdp_orders(void);
Suite *make_suite_test_xrdp_sec_process_mcs_data(void);
Suite *make_suite_test_xrdp_channel(void);
Suite *make_suite_test_xrdp_multitransport(void);
Suite *make_suite_test_xrdp_rdpeudp(void);
Suite *make_suite_test_xrdp_rdpeudp_conn(void);
Suite *make_suite_test_xrdp_rdpemt(void);
Suite *make_suite_test_xrdp_soft_sync(void);

#endif /* TEST_LIBXRDP_H */
