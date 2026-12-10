/*
 * EmbedRunner shared guest RAM backend (D-40).
 *
 * Attaches to a named shared-memory object that the EmbedRunner core created
 * (emrun_transport::GuestRam), so the core and the guest share RAM zero-copy:
 *
 *   -object memory-backend-dgl-shm,id=ram0,name=dglr-1234-n0,size=1179648
 *   -machine dgl-node,memory-backend=ram0
 *
 * name= is the portable object name (1-30 characters from [A-Za-z0-9_.-]);
 * the OS object is /<name> (POSIX shm_open) or Local\<name> (Windows named
 * file mapping). The backend never creates, resizes or unlinks the object:
 * the core owns its lifetime. size= must equal the object's size.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "system/hostmem.h"
#include "system/memory.h"

#define TYPE_MEMORY_BACKEND_DGL_SHM "memory-backend-dgl-shm"
OBJECT_DECLARE_SIMPLE_TYPE(DglShmBackend, MEMORY_BACKEND_DGL_SHM)

/* POSIX shm names are limited to 31 bytes on macOS, including the '/'. */
#define DGL_SHM_NAME_MAX 30

struct DglShmBackend {
    HostMemoryBackend parent_obj;

    char *name;
#ifdef _WIN32
    HANDLE mapping;
    void *view;
#endif
};

static bool dgl_shm_name_valid(const char *name)
{
    size_t len = name ? strlen(name) : 0;

    if (len == 0 || len > DGL_SHM_NAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (!g_ascii_isalnum(name[i]) && !strchr("_.-", name[i])) {
            return false;
        }
    }
    return true;
}

#ifndef _WIN32

static bool dgl_shm_attach(DglShmBackend *s, uint64_t size, Error **errp)
{
    HostMemoryBackend *backend = MEMORY_BACKEND(s);
    g_autofree char *os_name = g_strdup_printf("/%s", s->name);
    g_autofree char *mr_name = host_memory_backend_get_name(backend);
    struct stat st;
    int fd;

    fd = shm_open(os_name, O_RDWR, 0);
    if (fd < 0) {
        if (errno == ENOENT) {
            error_setg(errp, "shared guest RAM object '%s' does not exist "
                       "(the EmbedRunner core must create it first)", s->name);
        } else {
            error_setg_errno(errp, errno, "cannot open shared guest RAM '%s'",
                             s->name);
        }
        return false;
    }
    if (fstat(fd, &st) < 0) {
        error_setg_errno(errp, errno, "cannot stat shared guest RAM '%s'",
                         s->name);
        close(fd);
        return false;
    }
    if ((uint64_t)st.st_size != size) {
        /* Also catches size 0: QEMU would otherwise try to ftruncate it. */
        error_setg(errp, "shared guest RAM '%s' is 0x%" PRIx64 " bytes, but "
                   "size=0x%" PRIx64, s->name, (uint64_t)st.st_size, size);
        close(fd);
        return false;
    }
    /*
     * On success the RAMBlock owns fd and closes it when freed. RAM_NAMED_FILE:
     * the migration capability x-ignore-shared skips this block, whose content
     * the core saves and restores itself (snapshots, DGL-22).
     */
    if (!memory_region_init_ram_from_fd(&backend->mr, OBJECT(backend), mr_name,
                                        size, RAM_SHARED | RAM_NAMED_FILE, fd, 0,
                                        errp)) {
        close(fd);
        return false;
    }
    return true;
}

#else /* _WIN32 */

/*
 * UNTESTED: written from the DGL-3 spike (docs/research/guest-ram-shm.md §3)
 * and never compiled or run. QEMU has no fd-based RAM on Windows, so the view
 * is wrapped with memory_region_init_ram_ptr() (RAM_PREALLOC: QEMU does not
 * free it; we unmap it in finalize).
 */
static bool dgl_shm_attach(DglShmBackend *s, uint64_t size, Error **errp)
{
    HostMemoryBackend *backend = MEMORY_BACKEND(s);
    g_autofree char *os_name = g_strdup_printf("Local\\%s", s->name);
    g_autofree gunichar2 *wname = g_utf8_to_utf16(os_name, -1, NULL, NULL, NULL);
    g_autofree char *mr_name = host_memory_backend_get_name(backend);
    MEMORY_BASIC_INFORMATION info;

    s->mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, wname);
    if (!s->mapping) {
        error_setg_win32(errp, GetLastError(),
                         "cannot open shared guest RAM '%s' (the EmbedRunner "
                         "core must create it first)", s->name);
        return false;
    }
    s->view = MapViewOfFile(s->mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!s->view) {
        error_setg_win32(errp, GetLastError(), "cannot map shared guest RAM '%s'",
                         s->name);
        goto fail;
    }
    if (!VirtualQuery(s->view, &info, sizeof(info)) || info.RegionSize < size) {
        error_setg(errp, "shared guest RAM '%s' is smaller than size=0x%" PRIx64,
                   s->name, size);
        goto fail;
    }
    memory_region_init_ram_ptr(&backend->mr, OBJECT(backend), mr_name, size,
                               s->view);
    return true;

fail:
    if (s->view) {
        UnmapViewOfFile(s->view);
        s->view = NULL;
    }
    CloseHandle(s->mapping);
    s->mapping = NULL;
    return false;
}

#endif /* _WIN32 */

static bool dgl_shm_backend_alloc(HostMemoryBackend *backend, Error **errp)
{
    DglShmBackend *s = MEMORY_BACKEND_DGL_SHM(backend);

    if (!dgl_shm_name_valid(s->name)) {
        error_setg(errp, "memory-backend-dgl-shm: name= must be 1-%d "
                   "characters from [A-Za-z0-9_.-]", DGL_SHM_NAME_MAX);
        return false;
    }
    if (!backend->size) {
        error_setg(errp, "memory-backend-dgl-shm: size= must not be 0");
        return false;
    }
    if (!backend->share) {
        error_setg(errp, "memory-backend-dgl-shm: share=off is not supported");
        return false;
    }
    return dgl_shm_attach(s, backend->size, errp);
}

static char *dgl_shm_get_name(Object *obj, Error **errp)
{
    return g_strdup(MEMORY_BACKEND_DGL_SHM(obj)->name);
}

static void dgl_shm_set_name(Object *obj, const char *value, Error **errp)
{
    DglShmBackend *s = MEMORY_BACKEND_DGL_SHM(obj);

    if (host_memory_backend_mr_inited(MEMORY_BACKEND(obj))) {
        error_setg(errp, "cannot change property 'name' of %s",
                   object_get_typename(obj));
        return;
    }
    g_free(s->name);
    s->name = g_strdup(value);
}

static void dgl_shm_backend_instance_init(Object *obj)
{
    MEMORY_BACKEND(obj)->share = true;
}

static void dgl_shm_backend_instance_finalize(Object *obj)
{
    DglShmBackend *s = MEMORY_BACKEND_DGL_SHM(obj);

#ifdef _WIN32
    if (s->view) {
        UnmapViewOfFile(s->view);
    }
    if (s->mapping) {
        CloseHandle(s->mapping);
    }
#endif
    g_free(s->name);
}

static void dgl_shm_backend_class_init(ObjectClass *oc, const void *data)
{
    HostMemoryBackendClass *bc = MEMORY_BACKEND_CLASS(oc);

    bc->alloc = dgl_shm_backend_alloc;
    object_class_property_add_str(oc, "name", dgl_shm_get_name,
                                  dgl_shm_set_name);
    object_class_property_set_description(oc, "name",
        "Name of the shared guest RAM object created by the EmbedRunner core");
}

static const TypeInfo dgl_shm_backend_info = {
    .name = TYPE_MEMORY_BACKEND_DGL_SHM,
    .parent = TYPE_MEMORY_BACKEND,
    .instance_size = sizeof(DglShmBackend),
    .instance_init = dgl_shm_backend_instance_init,
    .instance_finalize = dgl_shm_backend_instance_finalize,
    .class_init = dgl_shm_backend_class_init,
};

static void dgl_shm_backend_register_types(void)
{
    type_register_static(&dgl_shm_backend_info);
}

type_init(dgl_shm_backend_register_types)
