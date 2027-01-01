/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Mods over the game's RomFS, read back through the image's tables as the game does.
 *   T=$(mktemp -d); mkdir -p $T/game/arc $T/game/audio/a
 *   echo index > $T/game/arc/data.trpfd; echo pack-data > $T/game/arc/data.trpfs; echo one > $T/game/audio/a/one.bin
 *   : > $T/game/audio/empty.bin; python3 build-romfs-index.py $T/game $T/romfs-layout.inc
 *   cc -fsanitize=address,undefined -I$T -I<folder of nxrecomp/ctx.h> test_romfs_mods.c romfs.c -o $T/test && $T/test $T */
#include "romfs.h"
#include "../ps5/game-api/pokopia_game_api.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef PokopiaGameRomfsFile RomfsExtent;
#include "romfs-layout.inc"
static PokopiaGameExports game;
const PokopiaGameExports *pokopia_game = &game;

static char root[512];
static uint64_t header[10];
static uint32_t word(uint64_t at) { uint32_t v; assert(hzn_romfs_read(root, at, &v, 4)); return v; }

static uint32_t hash(uint32_t parent, const char *name, size_t n)
{
    uint32_t h = parent ^ 123456789u;
    while (n--)
        h = (h >> 5 | h << 27) ^ (unsigned char)*name++;
    return h;
}

/* table 0: folders (name at 0x18), 1: files (name at 0x20) */
static uint32_t find(int table, uint32_t parent, const char *name, size_t n)
{
    const uint64_t *h = header + 1 + 4 * table;
    const unsigned text = table ? 0x20 : 0x18;
    uint32_t at = word(h[0] + hash(parent, name, n) % (h[1] / 4) * 4);
    while (at != UINT32_MAX) {
        char own[256] = "";
        const uint32_t length = word(h[2] + at + text - 4);
        assert(length < sizeof own && hzn_romfs_read(root, h[2] + at + text, own, length));
        if (word(h[2] + at) == parent && length == n && !memcmp(own, name, n))
            return at;
        at = word(h[2] + at + text - 8);
    }
    return at;
}

static char *load(const char *path, size_t *size)
{
    uint32_t folder = 0;
    for (const char *slash; (slash = strchr(path, '/')); path = slash + 1)
        if ((folder = find(0, folder, path, (size_t)(slash - path))) == UINT32_MAX)
            return NULL;
    const uint32_t file = find(1, folder, path, strlen(path));
    if (file == UINT32_MAX)
        return NULL;
    uint64_t place[2];
    assert(hzn_romfs_read(root, header[7] + file + 8, place, 16));
    char *data = calloc(1, place[1] + 1);
    assert(hzn_romfs_read(root, header[9] + place[0], data, place[1]));
    *size = place[1];
    return data;
}

static void expect(const char *path, const char *text)
{
    size_t size = 0;
    char *data = load(path, &size);
    if (!data != !text || (text && (size != strlen(text) || memcmp(data, text, size)))) {
        printf("FAIL %s: \"%s\", expected \"%s\"\n", path, data ? data : "(none)", text ? text : "(none)");
        exit(1);
    }
    free(data);
}

static unsigned list(uint32_t folder, uint32_t *folders)
{
    unsigned files = 0;
    ++*folders;
    for (uint32_t f = word(header[3] + folder + 12); f != UINT32_MAX; f = word(header[7] + f + 4), ++files)
        assert(word(header[7] + f) == folder);
    for (uint32_t d = word(header[3] + folder + 8); d != UINT32_MAX; d = word(header[3] + d + 4))
        files += list(d, folders);
    return files;
}

static void put(const char *base, const char *path, const char *text)
{
    char full[1024];
    snprintf(full, sizeof full, "%s/%s", base, path);
    for (char *p = full + strlen(base) + 1; (p = strchr(p, '/')); *p++ = '/')
        *p = 0, mkdir(full, 0777);
    FILE *f = fopen(full, "wb");
    assert(f && fputs(text, f) >= 0 && !fclose(f));
}

static void check_game(void)
{
    expect("arc/data.trpfs", "pack-data\n");
    expect("audio/a/one.bin", "one\n");
    expect("audio/empty.bin", "");
    expect("audio/none.bin", NULL);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    game.romfs_table_start = romfs_table_start;
    game.romfs_header = romfs_header, game.romfs_header_size = sizeof romfs_header;
    game.romfs_tables = romfs_tables, game.romfs_tables_size = sizeof romfs_tables;
    game.romfs_files = romfs_files, game.romfs_file_count = ROMFS_FILE_COUNT;
    snprintf(root, sizeof root, "%s/game", argv[1]);
    char mods[512];
    snprintf(mods, sizeof mods, "%s/mods", argv[1]);

    assert(hzn_romfs_read(root, 0, header, sizeof header));
    check_game();
    expect("arc/data.trpfd", "index\n");
    assert(hzn_romfs_add_mods(mods, stdout) == 0); /* no folder */
    mkdir(mods, 0777);
    put(mods, "readme.txt", "not a mod");
    assert(hzn_romfs_add_mods(mods, stdout) == 0);

    put(mods, "a-text/romfs/arc/data.trpfd", "a different, longer index\n");
    put(mods, "a-text/romfs/ik_message/dat/English/common/menu.dat", "menu");
    put(mods, "a-text/romfs/audio/a/two.bin", "two");
    put(mods, "a-text/romfs/audio/nothing.bin", "");
    put(mods, "a-text/romfs/.DS_Store", "x");
    put(mods, "a-text/readme.txt", "x");
    put(mods, "b-zip/Mod v2/atmosphere/contents/0100/romfs/ui/b.bin", "b");
    put(mods, "b-zip/Mod v2/atmosphere/contents/0100/romfs/audio/a/two.bin", "the second mod loses");
    put(mods, "c-plain/ui/c.bin", "c");
    for (int i = 0; i < 3000; ++i) {
        char path[64], text[16];
        snprintf(path, sizeof path, "d-many/romfs/many/%d/%d.bin", i % 50, i);
        snprintf(text, sizeof text, "%d", i);
        put(mods, path, text);
    }
    assert(hzn_romfs_add_mods(mods, stdout) == 3006);
    assert(hzn_romfs_read(root, 0, header, sizeof header) && hzn_romfs_verify_logged(root, stdout));
    check_game();
    expect("arc/data.trpfd", "a different, longer index\n");
    expect("ik_message/dat/English/common/menu.dat", "menu");
    expect("audio/a/two.bin", "two");
    expect("audio/nothing.bin", "");
    expect("ui/b.bin", "b");
    expect("ui/c.bin", "c");
    expect(".DS_Store", NULL);
    expect("readme.txt", NULL);
    for (int i = 0; i < 3000; ++i) {
        char path[64], text[16];
        snprintf(path, sizeof path, "many/%d/%d.bin", i % 50, i);
        snprintf(text, sizeof text, "%d", i);
        expect(path, text);
    }
    uint32_t folders = 0;
    const unsigned files = list(0, &folders);
    assert(files == ROMFS_FILE_COUNT + 3005 && folders == 1 + 3 + 4 + 1 + 51);
    /* across the game's last file, the padding and the first mod file */
    const uint64_t size = hzn_romfs_size();
    char *image = malloc(size), *again = malloc(size);
    assert(image && again && hzn_romfs_read(root, 0, image, size));
    for (uint64_t at = 0, step = 1; at < size; at += step, step = step % 977 + 13)
        assert(hzn_romfs_read(root, at, again + at, size - at < step ? size - at : step));
    for (uint64_t at = 0, step = 1; at < size; at += step, step = step % 977 + 13)
        assert(!memcmp(image + at, again + at, size - at < step ? size - at : step));
    free(image), free(again);
    puts("PASS mods over the RomFS");
    return 0;
}
