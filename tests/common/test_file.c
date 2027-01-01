#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "file.h"
#include "test_common.h"

START_TEST(test_config_path)
{
    char path[128];

    ck_assert_int_eq(file_config_path(path, sizeof(path),
                                      "/srv/a/custom.ini", "rsakeys.ini"), 0);
    ck_assert_str_eq(path, "/srv/a/rsakeys.ini");
    ck_assert_int_eq(file_config_path(path, sizeof(path),
                                      "/xrdp.ini", "gfx.toml"), 0);
    ck_assert_str_eq(path, "/gfx.toml");
    ck_assert_int_eq(file_config_path(path, sizeof(path),
                                      "xrdp.ini", "sesman.ini"), 0);
    ck_assert_str_eq(path, "sesman.ini");
    ck_assert_int_eq(file_config_path(path, sizeof(path),
                                      "./b/sesman.ini", "wm/start"), 0);
    ck_assert_str_eq(path, "./b/wm/start");
}
END_TEST

START_TEST(test_config_path_absolute)
{
    char path[128];

    ck_assert_int_eq(file_config_path(path, sizeof(path),
                                      "/srv/a/xrdp.ini", "/tls/key.pem"), 0);
    ck_assert_str_eq(path, "/tls/key.pem");
}
END_TEST

START_TEST(test_config_path_size)
{
    char path[sizeof("/cfg/key.pem")];

    ck_assert_int_eq(file_config_path(path, sizeof(path),
                                      "/cfg/xrdp.ini", "key.pem"), 0);
    ck_assert_str_eq(path, "/cfg/key.pem");
    ck_assert_int_ne(file_config_path(path, sizeof(path) - 1,
                                      "/cfg/xrdp.ini", "key.pem"), 0);
    ck_assert_str_eq(path, "");
}
END_TEST

Suite *
make_suite_test_file(void)
{
    Suite *s = suite_create("File");
    TCase *tc = tcase_create("Config paths");

    tcase_add_test(tc, test_config_path);
    tcase_add_test(tc, test_config_path_absolute);
    tcase_add_test(tc, test_config_path_size);
    suite_add_tcase(s, tc);
    return s;
}
