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

/* An emulator's save in base/where, last played `ago` seconds ago. */
static void emulator_save(const char *where, int n, long ago)
{
    static unsigned char data[50000];
    char path[PATH_ROOM];
    snprintf(path, sizeof path, "mkdir -p '%s/%s'", import_base, where);
    assert(!system(path));
    const size_t size = player_file(n, data);
    snprintf(path, sizeof path, "%s/%s/main", import_base, where);
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(data, 1, size, file) == size && !fclose(file));
    const struct timespec times[2] = {{.tv_sec = time(NULL) - ago}, {.tv_sec = time(NULL) - ago}};
    assert(!utimensat(AT_FDCWD, path, times, 0));
}

static bool has(const char *folder, const char *file)
{
    char path[PATH_ROOM];
    snprintf(path, sizeof path, "%s/%s", folder, file);
    return exists(path);
}

static void imports(const char *root)
{
    static char base[PATH_ROOM];
    HznFoundSave found[HZN_IMPORTS_LISTED], offered;
    char why[200], path[PATH_ROOM];
    snprintf(base, sizeof base, "%s-data", root);
    import_base = base;
    assert(!look_for_saves(found)); /* no emulator */
    /* other games and files beside it, two players, and Eden's layout; the last played first */
    emulator_save("mariachii/save/0100F43008C44000", 11, 300);
    emulator_save("mariachii/profiles/2/save/0100F43008C44000", 12, 200);
    emulator_save("prosperoeden/user/nand/user/save/0000000000000000/00112233445566778899AABBCCDDEEFF/0100F43008C44000", 13, 100);
    emulator_save("mariachii/save/0100A3D008C5C000", 14, 50); /* another game's, a file named main too */
    snprintf(path, sizeof path, "echo x > '%s/mariachii/save/notes.txt'", base);
    assert(!system(path));
    assert(look_for_saves(found) == 3);
    assert(!strcmp(found[0].from, "ProsperoEden") && !strcmp(found[1].from, "Mariachii profile 2") &&
           !strcmp(found[2].from, "Mariachii"));

    /* a first start: the last played is offered, once */
    hzn_save_backup_start(root, USER, stdout);
    idle();
    assert(hzn_save_import_offer(&offered) && !strcmp(offered.from, "ProsperoEden") && !hzn_save_import_offer(&offered));
    /* no: not asked again */
    hzn_save_import_decline();
    hzn_save_backup_start(root, USER, stdout);
    assert(!hzn_save_import_offer(&offered));
    /* requested while the salts are not known (the setup screen) and damaged: the start refuses it, changes nothing */
    snprintf(path, sizeof path, "%s/main", found[0].folder);
    assert(!truncate(path, 30000));
    hzn_save_backup_salts(NULL);
    assert(hzn_save_import_request(root, &found[0], why, sizeof why) && has(root, "import/save/main"));
    hzn_save_backup_salts(test_salts);
    hzn_save_backup_start(root, USER, stdout);
    idle();
    assert(hzn_save_import_result(why, sizeof why) && strstr(why, "nothing was changed") &&
           !hzn_save_import_result(why, sizeof why) && !has(root, "import") && !has(account, "main"));
    emulator_save("prosperoeden/user/nand/user/save/0000000000000000/00112233445566778899AABBCCDDEEFF/0100F43008C44000", 13, 100);

    /* into an empty profile; then the player plays on, and another one replaces that save, which stays */
    assert(hzn_save_import_request(root, &found[2], why, sizeof why));
    hzn_save_backup_start(root, USER, stdout);
    idle();
    assert(hzn_save_import_result(why, sizeof why) && !strcmp(why, "Your save from Mariachii is ready."));
    static unsigned char want[50000];
    size_t size = player_file(11, want), got;
    snprintf(path, sizeof path, "%s/main", account);
    unsigned char *there = read_file(path, &got);
    assert(there && got == size && !memcmp(there, want, size) && !has(root, "import"));
    free(there);
    save(5);
    sleep(1);
    assert(hzn_save_import_request(root, &found[1], why, sizeof why));
    hzn_save_backup_start(root, USER, stdout);
    idle();
    char names[HZN_BACKUPS_LISTED][HZN_BACKUP_NAME];
    assert(hzn_save_backup_list(names) >= 2 && holds(account, 12));
    bool kept = false;
    for (unsigned i = 0; i < hzn_save_backup_list(names); ++i) {
        snprintf(path, sizeof path, "%s/backups/%s", root, names[i]);
        kept = kept || holds(path, 5);
    }
    assert(kept);

    /* the save replaced is the same as an old backup that thinning out would remove: it must still be kept */
    snprintf(path, sizeof path, "%s/backups", root);
    remove_folder(path, 0);
    save(21);
    snprintf(path, sizeof path, "mkdir -p '%s/backups/2026-01-01_01-00-00' && cp -r '%s/.' '%s/backups/2026-01-01_01-00-00/' && "
             "for h in 02 03 04; do mkdir '%s/backups/2026-01-01_'$h-00-00; done", root, account, root, root);
    assert(!system(path));
    assert(hzn_save_import_request(root, &found[2], why, sizeof why));
    hzn_save_backup_start(root, USER, stdout);
    idle();
    kept = false;
    for (unsigned i = 0, n = hzn_save_backup_list(names); i < n; ++i) {
        snprintf(path, sizeof path, "%s/backups/%s", root, names[i]);
        kept = kept || holds(path, 21);
    }
    assert(kept);
    /* going back to the backup that is the same as the current save still works */
    save(22);
    snprintf(path, sizeof path, "mkdir -p '%s/backups/2026-01-02_01-00-00' && cp -r '%s/.' '%s/backups/2026-01-02_01-00-00/'", root,
             account, root);
    assert(!system(path) && hzn_save_backup_request("2026-01-02_01-00-00"));
    hzn_save_backup_start(root, USER, stdout);
    idle();
    assert(holds(account, 22));

    /* taken back before the start, and a damaged one */
    assert(hzn_save_import_request(root, &found[0], why, sizeof why));
    hzn_save_import_cancel(root);
    assert(!has(root, "import"));
    snprintf(path, sizeof path, "%s/main", found[0].folder);
    assert(!truncate(path, 30000) && !hzn_save_import_request(root, &found[0], why, sizeof why) && strstr(why, "damaged") &&
           !has(root, "import"));
    /* the emulators' files are as they were */
    assert(has(found[2].folder, "main"));
    puts("emulator saves: ok");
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
    snprintf(path, sizeof path, "%s-import", argv[1]);
    assert(!mkdir(path, 0777));
    imports(path);
    puts("save backups: ok");
    return 0;
}
