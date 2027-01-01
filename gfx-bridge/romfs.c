/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "romfs.h"

#include <errno.h>
#include <dirent.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <windows.h>
#define seek_file _fseeki64
#define tell_file _ftelli64
#else
#define seek_file fseeko
#define tell_file ftello
#endif

#include "../ps5/game-api/pokopia_game_api.h"

/* The RomFS index is generated from the player's dump and lives in the game module. With mods, the index is a rebuilt
 * one that also has their files (hzn_romfs_add_mods). */
typedef PokopiaGameRomfsFile RomfsExtent;
static struct {
    bool on;
    uint64_t table_start;
    uint8_t *header, *tables;
    size_t tables_size;
    RomfsExtent *files; /* by offset; a mod's file has its absolute path */
    size_t file_count;
} modded;
#define ROMFS_FILE_COUNT (modded.on ? modded.file_count : pokopia_game->romfs_file_count)
#define romfs_table_start (modded.on ? modded.table_start : pokopia_game->romfs_table_start)
#define romfs_header (modded.on ? (const uint8_t *)modded.header : pokopia_game->romfs_header)
#define romfs_tables (modded.on ? (const uint8_t *)modded.tables : pokopia_game->romfs_tables)
#define romfs_files (modded.on ? (const RomfsExtent *)modded.files : pokopia_game->romfs_files)
#define romfs_header_size (pokopia_game->romfs_header_size)
#define romfs_tables_size (modded.on ? modded.tables_size : pokopia_game->romfs_tables_size)

static FILE *open_file(const char *root, const char *relative)
{
    char path[2048];
    if (relative[0] == '/')
        return fopen(relative, "rb");
    int length = snprintf(path, sizeof path, "%s/%s", root, relative);
    if (length < 0 || (size_t)length >= sizeof path) {
        errno = ENAMETOOLONG;
        return NULL;
    }
#ifdef _WIN32
    wchar_t wide[2048];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                             (int)(sizeof wide / sizeof wide[0]))) {
        errno = EINVAL;
        return NULL;
    }
    FILE *file = NULL;
    int error = _wfopen_s(&file, wide, L"rb");
    if (error != 0) {
        errno = error;
        return NULL;
    }
    return file;
#else
    return fopen(path, "rb");
#endif
}

uint64_t hzn_romfs_size(void)
{
    return romfs_table_start + romfs_tables_size;
}

static bool verify_error(FILE *log, const char *path, const char *operation, int error)
{
    if (log) {
        fprintf(log, "Pokopia RomFS verify failed path=\"%s\" operation=%s errno=%d\n",
                path, operation, error);
        fflush(log);
    }
    return false;
}

bool hzn_romfs_verify_logged(const char *root, FILE *log)
{
    if (!root || !*root)
        return verify_error(log, "", "root", EINVAL);
    size_t count = ROMFS_FILE_COUNT;
    for (size_t index = 0; index < count; ++index) {
        const RomfsExtent *extent = &romfs_files[index];
        if (extent->path[0] == '/')
            continue; /* a mod's: its size was just read */
        FILE *file = open_file(root, extent->path);
        if (!file)
            return verify_error(log, extent->path, "open", errno);
        const int seek = seek_file(file, 0, SEEK_END);
        const int64_t bytes = seek == 0 ? tell_file(file) : -1;
        const int error = errno;
        fclose(file);
        if (bytes < 0)
            return verify_error(log, extent->path, seek == 0 ? "tell" : "seek", error);
        if ((uint64_t)bytes != extent->bytes) {
            if (log) {
                fprintf(log, "Pokopia RomFS verify failed path=\"%s\" bytes=%" PRIi64 " expected=%" PRIu64 "\n",
                        extent->path, bytes, extent->bytes);
                fflush(log);
            }
            return false;
        }
    }
    return true;
}

bool hzn_romfs_verify(const char *root)
{
    return hzn_romfs_verify_logged(root, NULL);
}

bool hzn_romfs_read_payload(const char *root, uint64_t offset, void *destination, size_t bytes,
                            HznRomfsPayload *first)
{
    HznRomfsPayload payload = {0};
    if (first)
        *first = payload;
    uint64_t size = hzn_romfs_size();
    if (offset > size || bytes > size - offset || (!destination && bytes))
        return false;
    uint8_t *output = destination;
    const uint64_t end = offset + bytes;
    size_t file_count = ROMFS_FILE_COUNT;
    /* The first file that ends past the offset: mods can add thousands. */
    size_t file_index = 0;
    for (size_t high = file_count; file_index < high;) {
        const size_t middle = file_index + (high - file_index) / 2;
        if (romfs_files[middle].offset + romfs_files[middle].bytes <= offset)
            file_index = middle + 1;
        else
            high = middle;
    }

    while (offset < end) {
        const uint8_t *metadata = NULL;
        uint64_t stop = end;
        if (offset < romfs_header_size) {
            if (stop > romfs_header_size)
                stop = romfs_header_size;
            metadata = romfs_header + offset;
        } else if (offset >= romfs_table_start) {
            metadata = romfs_tables + (offset - romfs_table_start);
        } else {
            while (file_index < file_count &&
                   romfs_files[file_index].offset + romfs_files[file_index].bytes <= offset)
                ++file_index;
            if (file_index == file_count) {
                if (stop > romfs_table_start)
                    stop = romfs_table_start;
            } else {
                const RomfsExtent *extent = &romfs_files[file_index];
                if (offset >= extent->offset) {
                    if (stop > extent->offset + extent->bytes)
                        stop = extent->offset + extent->bytes;
                    if (!root || !*root)
                        return false;
                    FILE *file = open_file(root, extent->path);
                    if (!file)
                        return false;
                    size_t span = (size_t)(stop - offset);
                    const uint64_t file_offset = offset - extent->offset;
                    bool read = seek_file(file, (int64_t)file_offset, SEEK_SET) == 0 &&
                                fread(output, 1, span, file) == span;
                    fclose(file);
                    if (!read)
                        return false;
                    if (first && !payload.path)
                        payload = (HznRomfsPayload){extent->path, file_offset, span};
                    output += span;
                    offset = stop;
                    continue;
                }
                if (stop > extent->offset)
                    stop = extent->offset;
            }
        }
        size_t span = (size_t)(stop - offset);
        if (metadata)
            memcpy(output, metadata, span);
        else
            memset(output, 0, span);
        output += span;
        offset = stop;
    }
    if (first)
        *first = payload;
    return true;
}

bool hzn_romfs_read(const char *root, uint64_t offset, void *destination, size_t bytes)
{
    return hzn_romfs_read_payload(root, offset, destination, bytes, NULL);
}

#undef ROMFS_FILE_COUNT
#undef romfs_table_start
#undef romfs_header
#undef romfs_tables
#undef romfs_files
#undef romfs_header_size
#undef romfs_tables_size

/* --- mods -------------------------------------------------------------------------------------------------------
 * mods/<name>/romfs/... is laid over the game's files: a file the game also has is taken from the mod, a new one is
 * added. The game finds its files through the tables of the RomFS image, so those are built again with all of them.
 * The game's own files stay where they are in the image; the mods' come behind them. */
enum { MOD_DEPTH = 16, MOD_FILES = 100000, ROMFS_NONE = -1 };

typedef struct {
    char *path;      /* in the RomFS, without a leading slash */
    char *host;      /* NULL: the game's own */
    uint64_t bytes, offset;
    uint32_t rank;   /* the mod's place in the list; the game's own files come last */
} ModFile;

typedef struct {
    ModFile *items;
    size_t count, room;
    bool failed;
} ModFiles;

static void mod_file_add(ModFiles *list, const char *path, const char *host, uint64_t bytes, uint64_t offset, uint32_t rank)
{
    if (list->count == list->room) {
        const size_t room = list->room ? list->room * 2 : 256;
        ModFile *grown = realloc(list->items, room * sizeof *grown);
        if (!grown) {
            list->failed = true;
            return;
        }
        list->items = grown;
        list->room = room;
    }
    ModFile file = {strdup(path), host ? strdup(host) : NULL, bytes, offset, rank};
    if (!file.path || (host && !file.host)) {
        free(file.path);
        free(file.host);
        list->failed = true;
        return;
    }
    list->items[list->count++] = file;
}

static void mod_files_free(ModFiles *list)
{
    for (size_t i = 0; i < list->count; ++i) {
        free(list->items[i].path);
        free(list->items[i].host);
    }
    free(list->items);
    *list = (ModFiles){0};
}

static bool is_folder(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static bool ignored_name(const char *name)
{
    return name[0] == '.' || !strcmp(name, "desktop.ini") || !strcmp(name, "Thumbs.db");
}

static void mod_walk(ModFiles *list, const char *host, const char *path, unsigned depth, uint32_t rank)
{
    DIR *folder = depth < MOD_DEPTH ? opendir(host) : NULL;
    if (!folder)
        return;
    for (struct dirent *entry; !list->failed && list->count < MOD_FILES && (entry = readdir(folder));) {
        char next_host[1024], next_path[768];
        struct stat info;
        if (ignored_name(entry->d_name) ||
            (size_t)snprintf(next_host, sizeof next_host, "%s/%s", host, entry->d_name) >= sizeof next_host ||
            (size_t)snprintf(next_path, sizeof next_path, "%s%s%s", path, *path ? "/" : "", entry->d_name) >= sizeof next_path ||
            stat(next_host, &info))
            continue;
        if (S_ISDIR(info.st_mode))
            mod_walk(list, next_host, next_path, depth + 1, rank);
        else if (S_ISREG(info.st_mode))
            mod_file_add(list, next_path, next_host, (uint64_t)info.st_size, 0, rank);
    }
    closedir(folder);
}

/* The mod's "romfs" folder, also inside others (atmosphere/contents/<id>/romfs, or a folder left by the ZIP). */
static bool find_romfs(const char *folder, unsigned depth, char *out, size_t size)
{
    if ((size_t)snprintf(out, size, "%s/romfs", folder) < size && is_folder(out))
        return true;
    DIR *dir = depth ? opendir(folder) : NULL;
    bool found = false;
    for (struct dirent *entry; dir && !found && (entry = readdir(dir));) {
        char next[1024];
        if (!ignored_name(entry->d_name) &&
            (size_t)snprintf(next, sizeof next, "%s/%s", folder, entry->d_name) < sizeof next && is_folder(next))
            found = find_romfs(next, depth - 1, out, size);
    }
    if (dir)
        closedir(dir);
    return found;
}

/* A folder's files follow each other when '/' sorts before every other character. */
static int compare_paths(const char *a, const char *b)
{
    while (*a && *a == *b)
        ++a, ++b;
    const int x = *a == '/' ? 1 : (unsigned char)*a, y = *b == '/' ? 1 : (unsigned char)*b;
    return x - y;
}

static int compare_mod_files(const void *a, const void *b)
{
    const ModFile *x = a, *y = b;
    const int order = compare_paths(x->path, y->path);
    return order ? order : x->rank < y->rank ? -1 : x->rank > y->rank;
}

static int compare_offsets(const void *a, const void *b)
{
    const RomfsExtent *x = a, *y = b;
    if (x->offset != y->offset)
        return x->offset < y->offset ? -1 : 1;
    return x->bytes < y->bytes ? -1 : x->bytes > y->bytes; /* an empty file shares the next one's offset */
}

static int compare_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof v); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, sizeof v); }

static uint32_t table_buckets(size_t entries)
{
    uint32_t n = (uint32_t)entries;
    if (n < 3)
        return 3;
    if (n < 19)
        return n | 1;
    while (!(n % 2) || !(n % 3) || !(n % 5) || !(n % 7) || !(n % 11) || !(n % 13) || !(n % 17))
        ++n;
    return n;
}

static uint32_t name_hash(uint32_t parent, const char *name, size_t length)
{
    uint32_t hash = parent ^ 123456789u;
    for (size_t i = 0; i < length; ++i)
        hash = (hash >> 5 | hash << 27) ^ (unsigned char)name[i];
    return hash;
}

static uint64_t align_up(uint64_t value, uint64_t unit) { return (value + unit - 1) & ~(unit - 1); }

/* Folder entry: parent, next sibling, first folder, first file, next of its hash, name size, name.
 * File entry: parent, next sibling, offset (64), size (64), next of its hash, name size, name.
 * Entries name each other by their offset in the table. */
static bool build_tables(const ModFile *files, size_t count)
{
    size_t folders = 1, folder_bytes = 0x18, file_bytes = 0;
    for (size_t i = 0; i < count; ++i) {
        const char *path = files[i].path, *last = i ? files[i - 1].path : "", *name = path;
        for (const char *slash; (slash = strchr(name, '/')); name = slash + 1)
            if (strncmp(path, last, (size_t)(slash + 1 - path))) { /* a folder the file before was not in */
                ++folders;
                folder_bytes += 0x18 + align_up((uint64_t)(slash - name), 4);
            }
        file_bytes += 0x20 + align_up(strlen(name), 4);
    }
    const uint32_t folder_buckets = table_buckets(folders), file_buckets = table_buckets(count);
    const size_t folder_hash = 0, folder_table = folder_hash + 4 * (size_t)folder_buckets,
                 file_hash = folder_table + folder_bytes, file_table = file_hash + 4 * (size_t)file_buckets,
                 total = file_table + file_bytes;
    uint8_t *out = calloc(1, total), *header = malloc(pokopia_game->romfs_header_size);
    uint32_t last_folder[MOD_DEPTH + 64], last_file[MOD_DEPTH + 64], stack[MOD_DEPTH + 64];
    if (!out || !header || folder_bytes > INT32_MAX || file_bytes > INT32_MAX) {
        free(out);
        free(header);
        return false;
    }
    memset(out + folder_hash, 0xff, 4 * (size_t)folder_buckets);
    memset(out + file_hash, 0xff, 4 * (size_t)file_buckets);
#define HASH_IN(buckets, n, table, at, field, hash) do { uint8_t *head_ = out + (buckets) + 4 * (size_t)((hash) % (n)); \
        memcpy(out + (table) + (at) + (field), head_, 4); put32(head_, (at)); } while (0)
    uint8_t *root = out + folder_table;
    put32(root + 4, (uint32_t)ROMFS_NONE), put32(root + 8, (uint32_t)ROMFS_NONE), put32(root + 12, (uint32_t)ROMFS_NONE);
    HASH_IN(folder_hash, folder_buckets, folder_table, 0u, 0x10, name_hash(0, "", 0));
    stack[0] = 0, last_folder[0] = last_file[0] = (uint32_t)ROMFS_NONE;
    uint32_t folder_at = 0x18, file_at = 0;
    bool ok = true;
    for (size_t i = 0; i < count && ok; ++i) {
        const char *path = files[i].path, *last = i ? files[i - 1].path : "", *name = path;
        unsigned depth = 0;
        for (const char *slash; (slash = strchr(name, '/')); name = slash + 1) {
            if (++depth >= sizeof stack / sizeof *stack) {
                ok = false;
                break;
            }
            if (!strncmp(path, last, (size_t)(slash + 1 - path)))
                continue;
            const size_t length = (size_t)(slash - name);
            const uint32_t parent = stack[depth - 1];
            uint8_t *entry = out + folder_table + folder_at;
            put32(entry, parent);
            put32(entry + 4, (uint32_t)ROMFS_NONE), put32(entry + 8, (uint32_t)ROMFS_NONE), put32(entry + 12, (uint32_t)ROMFS_NONE);
            put32(entry + 0x14, (uint32_t)length);
            memcpy(entry + 0x18, name, length);
            if (last_folder[depth - 1] == (uint32_t)ROMFS_NONE)
                put32(out + folder_table + parent + 8, folder_at);
            else
                put32(out + folder_table + last_folder[depth - 1] + 4, folder_at);
            HASH_IN(folder_hash, folder_buckets, folder_table, folder_at, 0x10, name_hash(parent, name, length));
            last_folder[depth - 1] = stack[depth] = folder_at;
            last_folder[depth] = last_file[depth] = (uint32_t)ROMFS_NONE;
            folder_at += 0x18 + (uint32_t)align_up(length, 4);
        }
        if (!ok)
            break;
        const size_t length = strlen(name);
        uint8_t *entry = out + file_table + file_at;
        put32(entry, stack[depth]), put32(entry + 4, (uint32_t)ROMFS_NONE);
        uint64_t data;
        memcpy(&data, pokopia_game->romfs_header + 0x48, sizeof data);
        put64(entry + 8, files[i].offset - data), put64(entry + 16, files[i].bytes);
        put32(entry + 0x1c, (uint32_t)length);
        memcpy(entry + 0x20, name, length);
        if (last_file[depth] == (uint32_t)ROMFS_NONE)
            put32(out + folder_table + stack[depth] + 12, file_at);
        else
            put32(out + file_table + last_file[depth] + 4, file_at);
        HASH_IN(file_hash, file_buckets, file_table, file_at, 0x18, name_hash(stack[depth], name, length));
        last_file[depth] = file_at;
        file_at += 0x20 + (uint32_t)align_up(length, 4);
    }
#undef HASH_IN
    if (!ok || folder_at != folder_bytes || file_at != file_bytes) {
        free(out);
        free(header);
        return false;
    }
    memcpy(header, pokopia_game->romfs_header, pokopia_game->romfs_header_size);
    const size_t starts[4] = {folder_hash, folder_table, file_hash, file_table};
    const size_t sizes[4] = {4 * (size_t)folder_buckets, folder_bytes, 4 * (size_t)file_buckets, file_bytes};
    for (unsigned i = 0; i < 4; ++i) {
        put64(header + 8 + 16 * i, modded.table_start + starts[i]);
        put64(header + 16 + 16 * i, sizes[i]);
    }
    modded.header = header;
    modded.tables = out;
    modded.tables_size = total;
    return true;
}

int hzn_romfs_add_mods(const char *folder, FILE *log)
{
    if (modded.on || pokopia_game->romfs_header_size < 0x50)
        return 0;
    DIR *dir = opendir(folder);
    if (!dir)
        return 0;
    enum { MODS = 256 };
    char *names[MODS];
    size_t mods = 0;
    for (struct dirent *entry; mods < MODS && (entry = readdir(dir));) {
        char path[1024];
        if (ignored_name(entry->d_name) ||
            (size_t)snprintf(path, sizeof path, "%s/%s", folder, entry->d_name) >= sizeof path || !is_folder(path))
            continue;
        if ((names[mods] = strdup(entry->d_name)))
            ++mods;
    }
    closedir(dir);
    qsort(names, mods, sizeof *names, compare_names);

    ModFiles all = {0};
    for (size_t i = 0; i < mods; ++i) {
        char path[1024], root[1024];
        const size_t before = all.count;
        snprintf(path, sizeof path, "%s/%s", folder, names[i]);
        mod_walk(&all, find_romfs(path, 6, root, sizeof root) ? root : path, "", 0, (uint32_t)i);
        if (log)
            fprintf(log, "Mods: \"%s\" has %zu files\n", names[i], all.count - before);
        free(names[i]);
    }
    if (!all.count && !all.failed) {
        mod_files_free(&all);
        return 0;
    }
    const size_t base = pokopia_game->romfs_file_count;
    for (size_t i = 0; i < base && !all.failed; ++i) {
        const RomfsExtent *own = &pokopia_game->romfs_files[i];
        mod_file_add(&all, own->path, NULL, own->bytes, own->offset, UINT32_MAX);
    }

    size_t kept = 0, replaced = 0, added = 0;
    uint64_t end = align_up(pokopia_game->romfs_table_start, 16);
    RomfsExtent *files = all.failed ? NULL : calloc(all.count, sizeof *files);
    if (files) {
        qsort(all.items, all.count, sizeof *all.items, compare_mod_files);
        for (size_t i = 0; i < all.count; ++i) {
            ModFile file = all.items[i];
            if (kept && !strcmp(all.items[kept - 1].path, file.path)) { /* an earlier mod, or a mod over the game */
                if (!file.host && all.items[kept - 1].host)
                    ++replaced;
                free(file.path);
                free(file.host);
                continue;
            }
            if (file.host) {
                ++added;
                file.offset = end;
                end = align_up(end + file.bytes, 16);
            }
            all.items[kept++] = file;
        }
        added -= replaced;
        all.count = kept;
        for (size_t i = 0; i < kept; ++i)
            files[i] = (RomfsExtent){all.items[i].offset, all.items[i].bytes, all.items[i].host ? all.items[i].host : all.items[i].path};
        qsort(files, kept, sizeof *files, compare_offsets);
        modded.table_start = end;
    }
    if (!files || !build_tables(all.items, kept)) {
        if (log)
            fprintf(log, "Mods: could not be added, the game starts without them\n");
        free(files);
        mod_files_free(&all);
        return -1;
    }
    modded.files = files; /* the paths stay, held by files[] */
    modded.file_count = kept;
    modded.on = true;
    free(all.items);
    if (log) {
        fprintf(log, "Mods: %zu of the game's files replaced, %zu added\n", replaced, added);
        fflush(log);
    }
    return (int)(replaced + added);
}
