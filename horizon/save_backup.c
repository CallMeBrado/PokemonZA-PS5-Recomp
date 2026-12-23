/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "save_backup.h"
#include "save_store.h"

#ifndef _WIN32
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SAVE_FILE "main" /* the whole save is this one file */

enum { PATH_ROOM = 1024, COPY_BUFFER = 1 << 20, INTERVAL_S = 30 * 60, KEEP_NEWEST = 3, KEEP_DAYS = 4 };

static char save_root[HZN_SAVE_PATH_MAX], account[HZN_SAVE_PATH_MAX];
static FILE *backup_log;
static time_t last_backup;
static int running, damaged;

static bool exists(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0;
}

static bool is_folder(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static bool copy_file(const char *from, const char *to)
{
    char *buffer = malloc(COPY_BUFFER);
    const int in = buffer ? open(from, O_RDONLY) : -1;
    const int out = in >= 0 ? open(to, O_WRONLY | O_CREAT | O_TRUNC, 0666) : -1;
    bool ok = out >= 0;
    while (ok) {
        const ssize_t got = read(in, buffer, COPY_BUFFER);
        if (got <= 0) {
            ok = got == 0;
            break;
        }
        for (ssize_t done = 0; ok && done < got;) {
            const ssize_t put = write(out, buffer + done, (size_t)(got - done));
            ok = put > 0;
            done += ok ? put : 0;
        }
    }
    ok = ok && fsync(out) == 0;
    if (in >= 0)
        close(in);
    if (out >= 0 && close(out))
        ok = false;
    free(buffer);
    chmod(to, 0666);
    return ok;
}

static bool copy_folder(const char *from, const char *to, int depth)
{
    if (depth > 4 || (mkdir(to, 0777) && errno != EEXIST))
        return false;
    chmod(to, 0777);
    DIR *dir = opendir(from);
    if (!dir)
        return false;
    bool ok = true;
    for (struct dirent *item; ok && (item = readdir(dir));) {
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, ".."))
            continue;
        char a[PATH_ROOM], b[PATH_ROOM];
        ok = snprintf(a, sizeof a, "%s/%s", from, item->d_name) < (int)sizeof a &&
             snprintf(b, sizeof b, "%s/%s", to, item->d_name) < (int)sizeof b &&
             (is_folder(a) ? copy_folder(a, b, depth + 1) : copy_file(a, b));
    }
    closedir(dir);
    return ok;
}

static void remove_folder(const char *path, int depth)
{
    DIR *dir = depth > 4 ? NULL : opendir(path);
    if (!dir)
        return;
    for (struct dirent *item; (item = readdir(dir));) {
        char below[PATH_ROOM];
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, "..") ||
            snprintf(below, sizeof below, "%s/%s", path, item->d_name) >= (int)sizeof below)
            continue;
        if (is_folder(below))
            remove_folder(below, depth + 1);
        else
            unlink(below);
    }
    closedir(dir);
    rmdir(path);
}

static unsigned char *read_file(const char *path, size_t *size)
{
    *size = 0;
    struct stat info;
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    unsigned char *data = fstat(fd, &info) || info.st_size <= 0 || info.st_size > (64 << 20)
                              ? NULL : malloc((size_t)info.st_size);
    while (data && *size < (size_t)info.st_size) {
        const ssize_t got = read(fd, data + *size, (size_t)info.st_size - *size);
        if (got <= 0) {
            free(data);
            data = NULL;
            break;
        }
        *size += (size_t)got;
    }
    close(fd);
    return data;
}

/* SHA-256 (FIPS 180-4), fed in pieces. */
typedef struct {
    uint32_t state[8];
    uint64_t bytes;
    unsigned char block[64];
} Sha256;

static void sha256_block(uint32_t state[8], const unsigned char *p)
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROTATE(x, n) ((x) >> (n) | (x) << (32 - (n)))
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; ++i)
        w[i] = w[i - 16] + (ROTATE(w[i - 15], 7) ^ ROTATE(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] +
               (ROTATE(w[i - 2], 17) ^ ROTATE(w[i - 2], 19) ^ w[i - 2] >> 10);
    memcpy(s, state, sizeof s);
    for (int i = 0; i < 64; ++i) {
        const uint32_t one = s[7] + (ROTATE(s[4], 6) ^ ROTATE(s[4], 11) ^ ROTATE(s[4], 25)) +
                             ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
        const uint32_t two = (ROTATE(s[0], 2) ^ ROTATE(s[0], 13) ^ ROTATE(s[0], 22)) +
                             ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        memmove(s + 1, s, 7 * sizeof s[0]);
        s[4] += one;
        s[0] = one + two;
    }
#undef ROTATE
    for (int i = 0; i < 8; ++i)
        state[i] += s[i];
}

static void sha256_add(Sha256 *h, const unsigned char *data, size_t size)
{
    while (size) {
        const size_t at = h->bytes % 64, n = size < 64 - at ? size : 64 - at;
        memcpy(h->block + at, data, n);
        h->bytes += n;
        data += n;
        size -= n;
        if (at + n == 64)
            sha256_block(h->state, h->block);
    }
}

static void sha256_end(Sha256 *h, unsigned char out[32])
{
    unsigned char tail[72] = {0x80};
    const uint64_t bits = h->bytes * 8;
    const size_t zeros = (119 - h->bytes % 64) % 64; /* up to the length's place */
    for (int i = 0; i < 8; ++i)
        tail[1 + zeros + i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_add(h, tail, 1 + zeros + 8);
    for (int i = 0; i < 32; ++i)
        out[i] = (unsigned char)(h->state[i / 4] >> (24 - 8 * (i % 4)));
}

static const unsigned char *salts;

void hzn_save_backup_salts(const uint8_t *in_game)
{
    /* Another version of the game may keep them elsewhere: then no save is judged. */
    static const unsigned char first[4] = {0x9e, 0xc9, 0x9c, 0xd7}, second[4] = {0xd6, 0xc0, 0x1c, 0x59};
    salts = in_game && !memcmp(in_game, first, 4) && !memcmp(in_game + HZN_SAVE_SALT, second, 4) ? in_game : NULL;
}

/* main ends with the SHA-256 of what is before it, between two salts from the game's own image. */
bool hzn_save_folder_whole(const char *folder)
{
    char path[PATH_ROOM];
    snprintf(path, sizeof path, "%s/" SAVE_FILE, folder);
    size_t size;
    unsigned char *data = salts ? read_file(path, &size) : NULL;
    if (!data)
        return true; /* a new save */
    bool whole = size > 32;
    if (whole) {
        Sha256 h = {.state = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab,
                              0x5be0cd19}};
        unsigned char hash[32];
        sha256_add(&h, salts, HZN_SAVE_SALT);
        sha256_add(&h, data, size - 32);
        sha256_add(&h, salts + HZN_SAVE_SALT, HZN_SAVE_SALT);
        sha256_end(&h, hash);
        whole = !memcmp(hash, data + size - 32, 32);
    }
    free(data);
    return whole;
}

static bool name_ok(const char *name) /* 2026-12-22_21-05-33 */
{
    static const char form[] = "dddd-dd-dd_dd-dd-dd";
    for (size_t i = 0; i < sizeof form; ++i)
        if (form[i] == 'd' ? name[i] < '0' || name[i] > '9' : name[i] != form[i])
            return false;
    return true;
}

static int newest_first(const void *a, const void *b) { return strcmp(b, a); }

static unsigned list(char names[][HZN_BACKUP_NAME], unsigned room)
{
    char path[PATH_ROOM];
    snprintf(path, sizeof path, "%s/backups", save_root);
    DIR *dir = save_root[0] ? opendir(path) : NULL;
    unsigned count = 0;
    for (struct dirent *item; dir && count < room && (item = readdir(dir));)
        if (name_ok(item->d_name))
            snprintf(names[count++], HZN_BACKUP_NAME, "%s", item->d_name);
    if (dir)
        closedir(dir);
    qsort(names, count, HZN_BACKUP_NAME, newest_first);
    return count;
}

unsigned hzn_save_backup_list(char names[HZN_BACKUPS_LISTED][HZN_BACKUP_NAME])
{
    return list(names, HZN_BACKUPS_LISTED);
}

static void prune(void)
{
    static char names[64][HZN_BACKUP_NAME];
    const unsigned count = list(names, 64);
    unsigned days = 0;
    for (unsigned i = KEEP_NEWEST; i < count; ++i) {
        if (strncmp(names[i], names[i - 1], 10) && days < KEEP_DAYS) { /* the newest of its day */
            ++days;
            continue;
        }
        char path[PATH_ROOM];
        snprintf(path, sizeof path, "%s/backups/%s", save_root, names[i]);
        remove_folder(path, 0);
    }
}

static bool same_player_file(const char *a, const char *b)
{
    char path[PATH_ROOM];
    size_t size_a, size_b;
    snprintf(path, sizeof path, "%s/" SAVE_FILE, a);
    unsigned char *data_a = read_file(path, &size_a);
    snprintf(path, sizeof path, "%s/" SAVE_FILE, b);
    unsigned char *data_b = read_file(path, &size_b);
    const bool same = data_a && data_b && size_a == size_b && !memcmp(data_a, data_b, size_a);
    free(data_a);
    free(data_b);
    return same;
}

static const char meanwhile[] = "the game saved meanwhile", have_it[] = "there is one of this save";

/* "" on success, else why there is no new backup. */
static const char *make_backup(void)
{
    char path[PATH_ROOM], partial[PATH_ROOM], final[PATH_ROOM], name[HZN_BACKUP_NAME];
    static char names[HZN_BACKUPS_LISTED][HZN_BACKUP_NAME];
    snprintf(path, sizeof path, "%s/" SAVE_FILE, account);
    if (!exists(path))
        return "no save yet";
    const unsigned commits = hzn_save_commits();
    if (commits & 1)
        return meanwhile;
    if (!hzn_save_folder_whole(account)) {
        __atomic_store_n(&damaged, 1, __ATOMIC_RELEASE);
        return "the save's player file is damaged";
    }
    const unsigned count = list(names, HZN_BACKUPS_LISTED);
    for (unsigned i = 0; i < count; ++i) {
        snprintf(path, sizeof path, "%s/backups/%s", save_root, names[i]);
        if (same_player_file(path, account))
            return have_it;
    }
    snprintf(path, sizeof path, "%s/backups", save_root);
    mkdir(path, 0777);
    chmod(path, 0777);
    snprintf(partial, sizeof partial, "%s/backups/partial", save_root);
    remove_folder(partial, 0);
    if (!copy_folder(account, partial, 0)) {
        remove_folder(partial, 0);
        return "the save could not be copied";
    }
    if (commits != hzn_save_commits()) { /* a mix of two saves */
        remove_folder(partial, 0);
        return meanwhile;
    }
    const time_t now = time(NULL);
    struct tm when;
    if (!gmtime_r(&now, &when) || !strftime(name, sizeof name, "%Y-%m-%d_%H-%M-%S", &when))
        return "no clock";
    snprintf(final, sizeof final, "%s/backups/%s", save_root, name);
    if (rename(partial, final)) {
        remove_folder(partial, 0);
        return "it could not be put in place";
    }
    return "";
}

static void *backup_main(void *unused)
{
    (void)unused;
    const char *const why = make_backup();
    if (!*why)
        prune();
    if (backup_log) {
        fprintf(backup_log, "Save backup: %s\n", *why ? why : "made");
        fflush(backup_log);
    }
    /* a copy the game saved over is tried again after the next save */
    if (why == meanwhile)
        __atomic_store_n(&last_backup, (time_t)0, __ATOMIC_RELEASE);
    __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
    return NULL;
}

static void begin(void)
{
    if (__atomic_exchange_n(&running, 1, __ATOMIC_ACQ_REL))
        return;
    __atomic_store_n(&last_backup, time(NULL), __ATOMIC_RELEASE);
    pthread_attr_t attr;
    pthread_t thread;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attr, backup_main, NULL))
        __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
    pthread_attr_destroy(&attr);
}

static void restore(uint64_t uid_hi, uint64_t uid_lo)
{
    char request[PATH_ROOM], from[PATH_ROOM], name[HZN_BACKUP_NAME] = {0};
    snprintf(request, sizeof request, "%s/restore.txt", save_root);
    FILE *file = fopen(request, "r");
    if (!file)
        return;
    const bool read = fgets(name, sizeof name, file) != NULL;
    fclose(file);
    name[strcspn(name, "\r\n")] = '\0';
    const char *result = "no such backup";
    snprintf(from, sizeof from, "%s/backups/%s", save_root, name);
    if (read && name_ok(name) && is_folder(from)) {
        /* The save replaced stays too: as a backup, or in before-restore when it is damaged. Not pruned here: the one
         * asked for must still be there. */
        char aside[PATH_ROOM];
        snprintf(aside, sizeof aside, "%s/before-restore", save_root);
        remove_folder(aside, 0);
        const bool whole = hzn_save_folder_whole(account);
        const char *const why = whole ? make_backup() : "";
        if (whole ? *why && why != have_it && strcmp(why, "no save yet")
                  : !copy_folder(account, aside, 0))
            result = "the current save could not be copied, so nothing was changed";
        else
            result = hzn_save_replace(save_root, uid_hi, uid_lo, from) ? "failed" : "done";
    }
    unlink(request);
    if (backup_log)
        fprintf(backup_log, "Save restore %s: %s\n", name, result);
}

void hzn_save_backup_start(const char *root, uint64_t uid_hi, uint64_t uid_lo, FILE *log)
{
    backup_log = log;
    hzn_save_log = log;
    snprintf(save_root, sizeof save_root, "%s", root);
    if (hzn_save_open_account(root, uid_hi, uid_lo, account)) /* finishes a commit that was cut off, too */
        return; /* no save yet; account is its path all the same */
    restore(uid_hi, uid_lo);
    begin();
}

void hzn_save_backup_commit(void)
{
    if (save_root[0] && account[0] &&
        time(NULL) - __atomic_load_n(&last_backup, __ATOMIC_ACQUIRE) >= INTERVAL_S)
        begin();
}

void hzn_save_backup_label(const char *name, char *out, size_t room)
{
    struct tm when = {0}, local;
    if (!name_ok(name)) {
        snprintf(out, room, "-");
        return;
    }
    when.tm_year = atoi(name) - 1900;
    when.tm_mon = atoi(name + 5) - 1;
    when.tm_mday = atoi(name + 8);
    /* Days since 1970 by hand: timegm is not everywhere. */
    int y = when.tm_year + 1900, m = when.tm_mon + 1;
    y -= m <= 2;
    const int era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + when.tm_mday - 1;
    const long days = era * 146097L + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    const time_t utc = (time_t)days * 86400 + atoi(name + 11) * 3600 + atoi(name + 14) * 60 + atoi(name + 17);
    if (!localtime_r(&utc, &local) || !strftime(out, room, "%b %d, %H:%M", &local))
        snprintf(out, room, "%s", name);
}

bool hzn_save_backup_request(const char *name)
{
    char path[PATH_ROOM];
    if (!save_root[0] || !name_ok(name))
        return false;
    snprintf(path, sizeof path, "%s/restore.txt", save_root);
    FILE *file = fopen(path, "w");
    if (!file)
        return false;
    const bool written = fprintf(file, "%s\n", name) > 0;
    return fclose(file) == 0 && written;
}

bool hzn_save_backup_damaged(void) { return __atomic_exchange_n(&damaged, 0, __ATOMIC_ACQ_REL) != 0; }
#endif
