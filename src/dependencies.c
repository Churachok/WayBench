#include "collector.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

static const struct dependency {
    const char *name, *soname, *symbol, *package;
} optional[] = {
    {"wayland-client", "libwayland-client.so.0", "wl_display_connect_to_fd", "wayland"},
    {"DRM", "libdrm.so.2", "drmGetVersion", "libdrm"},
    {"EGL", "libEGL.so.1", "eglGetDisplay", "libglvnd"},
    {"Vulkan", "libvulkan.so.1", "vkEnumerateInstanceExtensionProperties", "vulkan-icd-loader"},
    {"VA-API", "libva.so.2", "vaInitialize", "libva"},
    {"FFmpeg", "libavcodec.so", "avcodec_version", "ffmpeg"},
    {"libevdev", "libevdev.so.2", "libevdev_new", "libevdev"},
    {"libinput", "libinput.so.10", "libinput_dispatch", "libinput"},
    {"libtracefs", "libtracefs.so.1", "tracefs_instance_create", "libtracefs"},
    {"libtraceevent", "libtraceevent.so.1", "tep_alloc", "libtraceevent"},
    {"libbpf", "libbpf.so.1", "bpf_object__open_file", "libbpf"},
    {"journald", "libsystemd.so.0", "sd_journal_open", "systemd-libs"}
};

static void check_libraries(enum status results[ARRAY_LEN(optional)])
{
    for (size_t i = 0; i < ARRAY_LEN(optional); ++i) {
        void *lib = dlopen(optional[i].soname, RTLD_LOCAL | RTLD_LAZY);
        results[i] = lib && dlsym(lib, optional[i].symbol) ? AVAILABLE : DEPENDENCY_MISSING;
        if (lib) dlclose(lib);
    }
}

void discover_optional_libraries(struct inventory *inv)
{
    enum status results[ARRAY_LEN(optional)];
    bool ok = false;
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            close(pipefd[0]);
            if (guard_memory(inv->probe_address_limit, inv->inherited_address_limit) < 0) _exit(1);
            check_libraries(results);
            _exit(write(pipefd[1], results, sizeof(results)) == (ssize_t)sizeof(results) ? 0 : 1);
        }
        close(pipefd[1]);
        struct pollfd read_fd = {pipefd[0], POLLIN, 0};
        ok = pid > 0 && poll(&read_fd, 1, 5000) > 0 &&
             read(pipefd[0], results, sizeof(results)) == (ssize_t)sizeof(results);
        close(pipefd[0]);
        if (pid > 0) {
            if (!ok) kill(pid, SIGKILL);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        }
    }
    json_object *libs = json_object_new_array();
    for (size_t i = 0; i < ARRAY_LEN(optional); ++i) {
        enum status status = ok ? results[i] : NOT_TESTED;
        json_object *item = status_json(status, status == AVAILABLE ? "Динамический символ доступен" :
            status == NOT_TESTED ? "Проверка библиотек не завершилась" :
            "Не удалось загрузить библиотеку или найти символ");
        json_object_object_add(item, "name", json_object_new_string(optional[i].name));
        json_object_object_add(item, "soname", json_object_new_string(optional[i].soname));
        json_object_object_add(item, "arch_package", json_object_new_string(optional[i].package));
        if (status == DEPENDENCY_MISSING) {
            char command[128];
            snprintf(command, sizeof(command), "sudo pacman -S --needed %s", optional[i].package);
            json_object_object_add(item, "install_command", json_object_new_string(command));
        }
        json_object_array_add(libs, item);
    }
    json_object_object_add(inv->interfaces, "optional_libraries", libs);
}
