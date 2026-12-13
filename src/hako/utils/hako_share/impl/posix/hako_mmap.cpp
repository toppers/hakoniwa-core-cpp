#include "utils/hako_share/impl/hako_mmap.hpp"
#include <algorithm>
#include <limits>
#include "utils/hako_share/impl/hako_utf8_path.hpp"
#include <cstdio>

typedef struct {
    int fd;
    size_t size;
    HakoMmapObjectType mmap_obj;
} HakoMmapFileHandleObjectType;

HakoMmapObjectType* hako_mmap_create(std::string &filepath, size_t size)
{
    if (hako_path_has_embedded_nul(filepath)) {
        fprintf(stderr, "ERROR: path contains a NUL character\n");
        return nullptr;
    }
    HakoMmapFileHandleObjectType *handle = (HakoMmapFileHandleObjectType *)malloc(sizeof(HakoMmapFileHandleObjectType));
    if (handle == nullptr) {
        return nullptr;
    }
    handle->fd = -1;
    handle->size = -1;
    handle->mmap_obj.mmap_addr = nullptr;
    handle->mmap_obj.obj = nullptr;
    struct stat stbuf;
    int ret = stat(filepath.c_str(), &stbuf);
    if ((ret < 0) || (stbuf.st_size < 0) || (static_cast<size_t>(stbuf.st_size) < size)) {
        int fd = open(filepath.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
        if (fd < 0) {
            printf("ERROR: can not create mmap file:%s\n", filepath.c_str());
            return nullptr;
        }
        if (size > static_cast<size_t>(std::numeric_limits<off_t>::max())) {
            close(fd);
            return nullptr;
        }
        if (truncate(filepath.c_str(), static_cast<off_t>(size)) != 0) {
            printf("ERROR: can not set size of mmap file:%s\n", filepath.c_str());
            perror("ftruncate");
            close(fd);
            return nullptr;
        }
        close(fd);
        printf("INFO: CREATED MMAP FILE: %s size=%zu\n", filepath.c_str(), size);
    }
    handle->mmap_obj.obj = handle;
    handle->size = size;
    handle->fd = open(filepath.c_str(), O_RDWR);
    if (handle->fd < 0) {
        hako_mmap_destroy(&handle->mmap_obj);
        return nullptr;
    }
    handle->mmap_obj.mmap_addr = mmap(NULL, 
        handle->size, PROT_READ|PROT_WRITE, MAP_SHARED, handle->fd, 0);
    if (handle->mmap_obj.mmap_addr == ((void*)-1)) {
        hako_mmap_destroy(&handle->mmap_obj);
        return nullptr;
    }
    return &handle->mmap_obj;
}

HakoMmapObjectType* hako_mmap_open(std::string &filepath)
{
    if (hako_path_has_embedded_nul(filepath)) {
        fprintf(stderr, "ERROR: path contains a NUL character\n");
        return nullptr;
    }
    HakoMmapFileHandleObjectType *handle = (HakoMmapFileHandleObjectType *)malloc(sizeof(HakoMmapFileHandleObjectType));
    if (handle == nullptr) {
        return nullptr;
    }
    handle->fd = -1;
    handle->size = -1;
    handle->mmap_obj.mmap_addr = nullptr;
    handle->mmap_obj.obj = nullptr;
    struct stat stbuf;
    int ret = stat(filepath.c_str(), &stbuf);
    if (ret < 0) {
        return nullptr;
    }
    handle->mmap_obj.obj = handle;
    handle->size = stbuf.st_size;
    handle->fd = open(filepath.c_str(), O_RDWR);
    if (handle->fd < 0) {
        hako_mmap_close(&handle->mmap_obj);
        return nullptr;
    }
    handle->mmap_obj.mmap_addr = mmap(NULL, 
        handle->size, PROT_READ|PROT_WRITE, MAP_SHARED, handle->fd, 0);
    if (handle->mmap_obj.mmap_addr == ((void*)-1)) {
        hako_mmap_close(&handle->mmap_obj);
        return nullptr;
    }
    return &handle->mmap_obj;
}

void hako_mmap_close(HakoMmapObjectType *handle)
{
    HakoMmapFileHandleObjectType *real;
    if (handle == nullptr) {
        return;
    }
    real = (HakoMmapFileHandleObjectType*)handle->obj;
    if (handle->mmap_addr != nullptr) {
        munmap(handle->mmap_addr, real->size);
    }
    if (real->fd >= 0) {
        close(real->fd);
    }
    free(real);
    return;
}

void hako_mmap_destroy(HakoMmapObjectType *handle)
{
    hako_mmap_close(handle);
    //TODO remove file
    return;
}
