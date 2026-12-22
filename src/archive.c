#include "waybench.h"

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <openssl/evp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIGEST_SIZE 32
#define HEX_SIZE (DIGEST_SIZE * 2)
#define VALIDATION_LIMIT (UINT64_C(64) * 1024 * MIB)

struct walk {
    struct archive *archive;
    FILE *checksums;
    json_object *files;
    uint64_t bytes, limit;
    size_t root_len;
};
static struct walk walk;

static bool safe_relative(const char *path)
{
    if (!path || !*path || *path == '/' || strlen(path) >= PATH_MAX) return false;
    while (*path) {
        size_t len = strcspn(path, "/");
        if (!len || (len == 1 && path[0] == '.') ||
            (len == 2 && path[0] == '.' && path[1] == '.') ||
            memchr(path, '\n', len) || memchr(path, '\r', len) || memchr(path, '\\', len))
            return false;
        path += len;
        if (*path && !*++path) return false;
    }
    return true;
}

static int digest_hex(EVP_MD_CTX *ctx, char hex[HEX_SIZE + 1])
{
    unsigned char digest[DIGEST_SIZE];
    unsigned len;
    if (EVP_DigestFinal_ex(ctx, digest, &len) != 1 || len != DIGEST_SIZE) return -1;
    for (unsigned i = 0; i < len; ++i) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    return 0;
}

static int transfer(const char *path, uint64_t expected, struct archive *dest,
                    char hex[HEX_SIZE + 1])
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    EVP_MD_CTX *digest = hex ? EVP_MD_CTX_new() : NULL;
    bool ok = !hex || (digest && EVP_DigestInit_ex(digest, EVP_sha256(), NULL) == 1);
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != expected) ok = false;
    unsigned char data[65536];
    uint64_t used = 0;
    while (ok && used < expected) {
        size_t remaining = expected - used < sizeof(data) ? (size_t)(expected - used) : sizeof(data);
        ssize_t n = read(fd, data, remaining);
        if (n <= 0) { ok = false; break; }
        used += (uint64_t)n;
        if (hex && EVP_DigestUpdate(digest, data, (size_t)n) != 1) ok = false;
        if (dest && archive_write_data(dest, data, (size_t)n) != n) ok = false;
    }
    if (ok && hex && digest_hex(digest, hex) < 0) ok = false;
    EVP_MD_CTX_free(digest);
    close(fd);
    return ok ? 0 : -1;
}

static int visit(const char *path, const struct stat *st, int type, struct FTW *where)
{
    if (!where->level || type == FTW_D) return 0;
    if (type != FTW_F || !S_ISREG(st->st_mode)) return 1;
    const char *relative = path + walk.root_len;
    if (*relative == '/') ++relative;
    if (!safe_relative(relative)) return 1;
    const char *leaf = strrchr(relative, '/');
    leaf = leaf ? leaf + 1 : relative;
    const char *temporary = strstr(leaf, ".tmp.");
    if (temporary && strlen(temporary + 5) == 6) return 0;
    if (!walk.archive && (!strcmp(relative, "checksums.sha256") ||
                          !strcmp(relative, "checksums.sha256.tmp"))) return 0;
    if ((uint64_t)st->st_size > walk.limit - walk.bytes) return 1;
    walk.bytes += (uint64_t)st->st_size;
    if (walk.archive) {
        struct archive_entry *entry = archive_entry_new();
        if (!entry) return 1;
        archive_entry_set_pathname(entry, relative);
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0600);
        archive_entry_set_size(entry, st->st_size);
        int result = archive_write_header(walk.archive, entry);
        archive_entry_free(entry);
        return result != ARCHIVE_OK || transfer(path, (uint64_t)st->st_size, walk.archive, NULL) < 0;
    }
    if (!strcmp(relative, "manifest.json")) return 0;
    if (walk.files) {
        json_object *item = json_object_new_object();
        json_object_object_add(item, "path", json_object_new_string(relative));
        json_object_object_add(item, "bytes", json_object_new_uint64((uint64_t)st->st_size));
        return json_object_array_add(walk.files, item) != 0;
    }
    char hex[HEX_SIZE + 1];
    if (transfer(path, (uint64_t)st->st_size, NULL, hex) < 0) return 1;
    return fprintf(walk.checksums, "%s  %s\n", hex, relative) < 0;
}

int make_manifest(const char *dir, uint64_t max_bytes)
{
    json_object *manifest = json_object_new_object(), *files = json_object_new_array();
    json_object_object_add(manifest, "format_version", json_object_new_int(WB_FORMAT_VERSION));
    json_object_object_add(manifest, "waybench_version", json_object_new_string(WB_VERSION));
    json_object_object_add(manifest, "files", files);
    json_object_object_add(manifest, "manifest", json_object_new_string("manifest.json"));
    json_object_object_add(manifest, "checksum_file", json_object_new_string("checksums.sha256"));
    walk = (struct walk){.files = files, .limit = max_bytes, .root_len = strlen(dir)};
    int result = nftw(dir, visit, 16, FTW_PHYS);
    if (!result) result = write_json(dir, "manifest.json", manifest);
    json_object_put(manifest);
    if (result) return -1;

    char path[PATH_MAX], temporary[PATH_MAX], manifest_path[PATH_MAX];
    if (!append_path(path, dir, "checksums.sha256") ||
        !append_path(temporary, dir, "checksums.sha256.tmp") ||
        !append_path(manifest_path, dir, "manifest.json")) return -1;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    FILE *checksums = fdopen(fd, "w");
    if (!checksums) { close(fd); unlink(temporary); return -1; }
    struct stat st;
    char hex[HEX_SIZE + 1];
    bool ok = stat(manifest_path, &st) == 0 &&
        transfer(manifest_path, (uint64_t)st.st_size, NULL, hex) == 0 &&
        fprintf(checksums, "%s  manifest.json\n", hex) >= 0;
    walk = (struct walk){.checksums = checksums, .limit = max_bytes, .root_len = strlen(dir)};
    if (ok && nftw(dir, visit, 16, FTW_PHYS) != 0) ok = false;
    if (ok && (fflush(checksums) < 0 || fsync(fd) < 0)) ok = false;
    if (fclose(checksums) != 0) ok = false;
    if (!ok || rename(temporary, path) < 0) {
        unlink(temporary);
        return -1;
    }
    return ok ? 0 : -1;
}

int make_archive(const char *path, uint64_t limit)
{
    char final[PATH_MAX];
    int n = snprintf(final, sizeof(final), "%s.tar.gz", path);
    if (n < 0 || (size_t)n >= sizeof(final)) return -1;
    return make_archive_at(path, final, limit);
}

int make_archive_at(const char *path, const char *final, uint64_t limit)
{
    char temporary[PATH_MAX];
    int n = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", final);
    if (n < 0 || (size_t)n >= sizeof(temporary)) return -1;
    int fd = mkstemp(temporary);
    if (fd < 0) return -1;
    struct archive *archive = archive_write_new();
    bool ok = archive &&
        archive_write_add_filter_gzip(archive) == ARCHIVE_OK &&
        archive_write_set_format_pax_restricted(archive) == ARCHIVE_OK &&
        archive_write_open_fd(archive, fd) == ARCHIVE_OK;
    walk = (struct walk){.archive = archive, .limit = limit, .root_len = strlen(path)};
    if (ok && nftw(path, visit, 16, FTW_PHYS)) ok = false;
    if (archive && archive_write_free(archive) != ARCHIVE_OK) ok = false;
    struct stat st;
    if (fstat(fd, &st) < 0 || (uint64_t)st.st_size > limit || fsync(fd) < 0) ok = false;
    if (close(fd) < 0) ok = false;
    if (ok && validate_archive(temporary) == 0 && link(temporary, final) == 0) {
        unlink(temporary);
        return 0;
    }
    unlink(temporary);
    return -1;
}

static int read_entry(struct archive *ar, uint64_t expected, char hex[HEX_SIZE + 1], char *text)
{
    EVP_MD_CTX *digest = EVP_MD_CTX_new();
    if (!digest) return -1;
    bool ok = EVP_DigestInit_ex(digest, EVP_sha256(), NULL) == 1;
    unsigned char data[65536];
    uint64_t used = 0;
    while (ok) {
        la_ssize_t n = archive_read_data(ar, data, sizeof(data));
        if (!n) break;
        if (n < 0 || (uint64_t)n > expected - used) { ok = false; break; }
        if (text) memcpy(text + used, data, (size_t)n);
        used += (uint64_t)n;
        if (EVP_DigestUpdate(digest, data, (size_t)n) != 1) ok = false;
    }
    if (text) {
        if (memchr(text, 0, (size_t)used)) ok = false;
        text[used] = 0;
    }
    if (ok && digest_hex(digest, hex) < 0) ok = false;
    EVP_MD_CTX_free(digest);
    return ok && used == expected ? 0 : -1;
}

static bool check_list(json_object *actual, char *checksums)
{
    char *cursor = checksums;
    size_t valid = 0;
    for (char *line; (line = strsep(&cursor, "\n")); ) {
        if (!*line && !cursor) break;
        if (strlen(line) <= HEX_SIZE + 2 || line[HEX_SIZE] != ' ' || line[HEX_SIZE + 1] != ' ')
            return false;
        line[HEX_SIZE] = 0;
        const char *path = line + HEX_SIZE + 2;
        json_object *value = NULL;
        if (!json_object_object_get_ex(actual, path, &value) ||
            strcmp(json_object_get_string(json_object_object_get(value, "sha256")), line)) return false;
        json_object_object_del(actual, path);
        ++valid;
    }
    return valid && json_object_object_length(actual) == 0;
}

static bool check_manifest(const char *text, json_object *actual)
{
    if (!text) return false;
    json_object *manifest = json_tokener_parse(text);
    if (!manifest || !json_object_is_type(manifest, json_type_object)) {
        json_object_put(manifest);
        return false;
    }
    json_object *version = json_object_object_get(manifest, "format_version");
    json_object *files = json_object_object_get(manifest, "files");
    json_object *seen = json_object_new_object();
    bool ok = seen && json_object_is_type(version, json_type_int) &&
        (json_object_get_int(version) == 1 || json_object_get_int(version) == WB_FORMAT_VERSION) && json_object_is_type(files, json_type_array) &&
        json_object_array_length(files) + 1 == (size_t)json_object_object_length(actual);
    for (size_t i = 0; ok && i < json_object_array_length(files); ++i) {
        json_object *item = json_object_array_get_idx(files, i);
        json_object *path = json_object_object_get(item, "path");
        json_object *size = json_object_object_get(item, "bytes");
        const char *name = json_object_get_string(path);
        json_object *record = name ? json_object_object_get(actual, name) : NULL;
        ok = json_object_is_type(path, json_type_string) && safe_relative(name) &&
             strcmp(name, "manifest.json") && json_object_object_get_ex(actual, name, NULL) &&
             !json_object_object_get_ex(seen, name, NULL) &&
             json_object_is_type(size, json_type_int) && json_object_get_int64(size) >= 0 &&
             json_object_get_uint64(size) == json_object_get_uint64(json_object_object_get(record, "bytes"));
        if (ok) json_object_object_add(seen, name, json_object_new_boolean(true));
    }
    json_object_put(seen);
    json_object_put(manifest);
    return ok;
}

int validate_archive(const char *path)
{
    struct archive *ar = archive_read_new();
    json_object *actual = json_object_new_object();
    char *checksums = NULL, *manifest = NULL;
    bool ok = ar && actual && archive_read_support_filter_gzip(ar) == ARCHIVE_OK &&
        archive_read_support_format_tar(ar) == ARCHIVE_OK &&
        archive_read_open_filename(ar, path, 65536) == ARCHIVE_OK;
    struct archive_entry *entry;
    uint64_t total = 0;
    int result = ARCHIVE_FATAL;
    while (ok && (result = archive_read_next_header(ar, &entry)) == ARCHIVE_OK) {
        const char *name = archive_entry_pathname(entry);
        la_int64_t size = archive_entry_size(entry);
        if (!name || !safe_relative(name) || archive_entry_filetype(entry) != AE_IFREG ||
            archive_entry_hardlink(entry) || archive_entry_symlink(entry) ||
            size < 0 || (uint64_t)size > VALIDATION_LIMIT - total ||
            json_object_object_length(actual) >= 50000) { ok = false; break; }
        total += (uint64_t)size;
        bool is_checksum = !strcmp(name, "checksums.sha256");
        bool is_manifest = !strcmp(name, "manifest.json");
        char **text = is_checksum ? &checksums : is_manifest ? &manifest : NULL;
        if (text) {
            if (*text || size > (la_int64_t)(16 * MIB)) { ok = false; break; }
            *text = malloc((size_t)size + 1);
            if (!*text) { ok = false; break; }
        }
        if (json_object_object_get_ex(actual, name, NULL)) { ok = false; break; }
        char hex[HEX_SIZE + 1];
        if (read_entry(ar, (uint64_t)size, hex, text ? *text : NULL) < 0) {
            ok = false;
            break;
        }
        if (!is_checksum) {
            json_object *record = json_object_new_object();
            json_object_object_add(record, "sha256", json_object_new_string(hex));
            json_object_object_add(record, "bytes", json_object_new_uint64((uint64_t)size));
            json_object_object_add(actual, name, record);
        }
    }
    if (ok) ok = archive_filter_code(ar, 0) == ARCHIVE_FILTER_GZIP && result == ARCHIVE_EOF &&
                 checksums && check_manifest(manifest, actual) && check_list(actual, checksums);
    if (ar && archive_read_free(ar) != ARCHIVE_OK) ok = false;
    json_object_put(actual);
    free(checksums);
    free(manifest);
    return ok ? 0 : -1;
}
