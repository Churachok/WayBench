#include "waybench.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>

enum medium { MEDIUM_INTERNAL, MEDIUM_EXTERNAL, MEDIUM_UNKNOWN };

static enum medium block_medium(const char *node, unsigned depth)
{
    if (depth >= 16) return MEDIUM_UNKNOWN;
    char path[PATH_MAX], current[PATH_MAX];
    if (!realpath(node, current)) return MEDIUM_UNKNOWN;
    if (strstr(current, "/usb") || strstr(current, "/firewire")) return MEDIUM_EXTERNAL;
    if (!append_path(path, current, "slaves")) return MEDIUM_UNKNOWN;
    DIR *slaves = opendir(path);
    if (slaves) {
        enum medium known = MEDIUM_INTERNAL;
        size_t count = 0;
        for (struct dirent *entry; (entry = readdir(slaves)); ) {
            char slave[PATH_MAX];
            if (entry->d_name[0] == '.' || !append_path(slave, path, entry->d_name)) continue;
            enum medium found = block_medium(slave, depth + 1);
            ++count;
            if (found == MEDIUM_EXTERNAL) { known = found; break; }
            if (found == MEDIUM_UNKNOWN) known = found;
        }
        closedir(slaves);
        if (count) return known;
    }
    for (;;) {
        if (append_path(path, current, "removable")) {
            struct reading removable = read_number(path);
            if (removable.status == AVAILABLE)
                return removable.value ? MEDIUM_EXTERNAL :
                    strstr(current, "/devices/virtual/") ? MEDIUM_UNKNOWN : MEDIUM_INTERNAL;
        }
        char *end = strrchr(current, '/');
        if (!end || end <= current + strlen("/sys/devices")) return MEDIUM_UNKNOWN;
        *end = 0;
    }
}

json_object *storage_info(const char *path, bool *allowed)
{
    struct stat st;
    struct statfs fs;
    *allowed = false;
    if (stat(path, &st) < 0 || !S_ISDIR(st.st_mode) || statfs(path, &fs) < 0)
        return status_json(READ_ERROR, "Не удалось определить файловую систему");
    const char *classification = "unverified";
    const char *reason = "Ядро не раскрыло физическое устройство файловой системы";
    enum status status = NOT_TESTED;
    unsigned long type = (unsigned long)fs.f_type;
    switch (type) {
    case 0x01021994UL: /* tmpfs */
    case 0x858458f6UL: /* ramfs */
        classification = "volatile";
        reason = "Результаты требуют постоянного накопителя";
        status = UNSUPPORTED;
        break;
    case 0x6969UL: /* NFS */
    case 0xff534d42UL: /* CIFS */
    case 0xfe534d42UL: /* SMB2 */
    case 0x01021997UL: /* 9P */
    case 0x00c36400UL: /* Ceph */
        classification = "network";
        reason = "Результаты требуют локального накопителя";
        status = UNSUPPORTED;
        break;
    default: {
        char sys[80];
        snprintf(sys, sizeof(sys), "/sys/dev/block/%u:%u", major(st.st_dev), minor(st.st_dev));
        enum medium medium = block_medium(sys, 0);
        if (medium == MEDIUM_EXTERNAL) {
            classification = "removable";
            reason = "Путь находится на съёмном накопителе";
            status = UNSUPPORTED;
        } else if (medium == MEDIUM_INTERNAL) {
            classification = "internal_block_device";
            reason = "Путь связан с несъёмным локальным блоковым устройством";
            status = AVAILABLE;
        }
        *allowed = medium != MEDIUM_EXTERNAL;
        break;
    }
    }
    json_object *obj = status_json(status, reason);
    json_object_object_add(obj, "classification", json_object_new_string(classification));
    return obj;
}
