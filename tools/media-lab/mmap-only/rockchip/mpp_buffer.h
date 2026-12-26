// MMAP-only lab shim. Fail every unexpected DMABUF operation.
#pragma once
typedef void *MppBuffer;
typedef void *MppBufferGroup;
enum { MPP_OK, MPP_BUFFER_TYPE_ION };
#define mpp_buffer_get_fd(...) (-1)
#define mpp_buffer_get_size(...) ((size_t)0)
#define mpp_buffer_get_ptr(...) NULL
#define mpp_buffer_group_get_internal(...) (-1)
#define mpp_buffer_get(...) (-1)
#define mpp_buffer_put(...) ((void)0)
#define mpp_buffer_group_put(...) ((void)0)
