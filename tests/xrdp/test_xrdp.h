#ifndef TEST_XRDP_H
#define TEST_XRDP_H

#include <check.h>

Suite *make_suite_test_bitmap_load(void);
Suite *make_suite_test_keymap_load(void);
Suite *make_suite_egfx_base_functions(void);
Suite *make_suite_region(void);
Suite *make_suite_tconfig_load_gfx(void);

Suite *make_suite_login(void);
Suite *make_suite_backend_input(void);
Suite *make_suite_test_xrdp_mt_listen(void);
#endif /* TEST_XRDP_H */
