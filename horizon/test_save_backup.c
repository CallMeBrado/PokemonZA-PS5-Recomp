/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Issue #19: automatic backups and going back to one. PC test (Linux):
 *     cc -D_GNU_SOURCE -I. horizon/test_save_backup.c horizon/save_store.c -lpthread -o /tmp/test_save_backup
 *     /tmp/test_save_backup /tmp/backup-test
 * With two more arguments (a folder holding main, a file with the salts), only says whether that save is whole. */
#include "save_backup.c"
#include <assert.h>

#define USER 0x1234, 0x5678

static void idle(void)
{
    while (__atomic_load_n(&running, __ATOMIC_ACQUIRE))
        usleep(1000);
}

static unsigned char test_salts[2 * HZN_SAVE_SALT] = {0x9e, 0xc9, 0x9c, 0xd7, 1, 2, 3, [HZN_SAVE_SALT] = 0xd6, 0xc0, 0x1c, 0x59, 9};

/* A save as the game lays it out: anything, then its salted hash. */
static size_t player_file(int n, unsigned char *out)
{
    enum { PLAIN = 40000 };
    for (size_t i = 0; i < PLAIN; ++i)
        out[i] = (unsigned char)((i * 2654435761u >> 13) + n);
    Sha256 h = {.state = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}};
    sha256_add(&h, test_salts, HZN_SAVE_SALT);
    sha256_add(&h, out, PLAIN);
    sha256_add(&h, test_salts + HZN_SAVE_SALT, HZN_SAVE_SALT);
    sha256_end(&h, out + PLAIN);
    return PLAIN + 32;
}

static void save(int n)
{
    static unsigned char data[50000];
    const size_t size = player_file(n, data);
    FILE *file;
    assert(!hzn_save_open_write(save_root, USER, "/main", &file));
    assert(!hzn_save_write_file(save_root, USER, file, 0, data, size, true, false));
    fclose(file);
    assert(!hzn_save_commit(save_root, USER));
}

static bool holds(const char *folder, int n)
{
    static unsigned char data[50000];
    const size_t size = player_file(n, data);
    char path[PATH_ROOM];
    snprintf(path, sizeof path, "%s/main", folder);
    size_t got;
    unsigned char *there = read_file(path, &got);
    const bool same = there && got >= size && !memcmp(there, data, size);
    free(there);
    return same;
}

int main(int argc, char **argv)
{
    hzn_save_backup_salts(test_salts);
    if (argc == 4) {
        size_t got;
        const unsigned char *given = read_file(argv[3], &got);
        assert(given && got == sizeof test_salts);
        hzn_save_backup_salts(given);
        assert(salts);
        puts(hzn_save_folder_whole(argv[2]) ? "whole" : "damaged");
        return 0;
    }
    assert(argc == 2);
    char names[HZN_BACKUPS_LISTED][HZN_BACKUP_NAME], path[PATH_ROOM];
    hzn_save_backup_start(argv[1], USER, stdout); /* nothing there yet */
    assert(!hzn_save_ensure_account(argv[1], USER));
    assert(!hzn_save_create_file(argv[1], USER, "/main", 0));
    save(1);
    hzn_save_backup_commit(); /* the first save is due at once */
    idle();
    assert(hzn_save_backup_list(names) == 1);
    save(2);
    hzn_save_backup_commit(); /* not due */
    idle();
    assert(hzn_save_backup_list(names) == 1);

    /* go back to save 1; save 2 becomes a backup */
    sleep(1);
    assert(!hzn_save_backup_request("../../etc") && hzn_save_backup_request(names[0]));
    hzn_save_backup_start(argv[1], USER, stdout);
    idle();
    assert(holds(account, 1) && hzn_save_backup_list(names) == 2);
    snprintf(path, sizeof path, "%s/backups/%s", argv[1], names[0]);
    assert(holds(path, 2));

    /* a damaged save: said, not backed up, and set aside when going back */
    snprintf(path, sizeof path, "%s/main", account);
    int fd = open(path, O_WRONLY);
    assert(pwrite(fd, "damage", 6, 0x1a0) == 6 && !close(fd));
    hzn_save_backup_start(argv[1], USER, stdout);
    idle();
    assert(hzn_save_backup_damaged() && !hzn_save_backup_damaged() && hzn_save_backup_list(names) == 2);
    assert(hzn_save_backup_request(names[0]));
    hzn_save_backup_start(argv[1], USER, stdout);
    idle();
    snprintf(path, sizeof path, "%s/before-restore/main", argv[1]);
    assert(holds(account, 2) && exists(path) && !hzn_save_backup_damaged());
    assert(truncate(path, 0x1a0) == 0);
    snprintf(path, sizeof path, "%s/before-restore", argv[1]);
    assert(!hzn_save_folder_whole(path)); /* cut short */

    /* what is kept: three newest, then one a day for four days */
    static const char *const made[] = {"2020-01-09_10-00-00", "2020-01-09_09-00-00", "2020-01-08_12-00-00",
        "2020-01-08_11-00-00", "2020-01-07_10-00-00", "2020-01-06_10-00-00", "2020-01-05_10-00-00"};
    for (int i = 0; i < 7; ++i) {
        snprintf(path, sizeof path, "%s/backups/%s", argv[1], made[i]);
        assert(!mkdir(path, 0777));
    }
    prune();
    assert(hzn_save_backup_list(names) == 7 && !strcmp(names[2], made[0]) && !strcmp(names[3], made[2]) &&
           !strcmp(names[6], made[6]));
    char label[32];
    setenv("TZ", "UTC", 1);
    tzset();
    hzn_save_backup_label("2026-12-22_21-05-33", label, sizeof label);
    assert(!strcmp(label, "Dec 22, 21:05"));
    puts("save backups: ok");
    return 0;
}
