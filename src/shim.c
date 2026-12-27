/*
 * cedar-mpp-shim: fake Rockchip MPP userspace runtime for Allwinner A733 (CedarX backend).
 * Drop-in replacement for librockchip_mpp.so.1 used by jellyfin-ffmpeg's
 * rkmpp hwaccel/encoders. Encoder path maps MPP -> libvencoder (CedarX).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <dlfcn.h>
#include <linux/dma-heap.h>

#include "rk_mpi.h"
#include "mpp_frame.h"
#include "mpp_packet.h"
#include "mpp_buffer.h"
#include "rk_venc_cfg.h"
#include "vencoder.h"
#include "vdecoder.h"
#include "memoryAdapter.h"

#define SHIM_MAGIC 0x524B4D50

static int g_dbg = -1;

/* Silence CedarX debug/info logs (they go to stdout and pollute Jellyfin logs). */
static void quiet_cedar_logs(void)
{
    int *lvl = (int *)dlsym(RTLD_DEFAULT, "GLOBAL_LOG_LEVEL");
    if (lvl) *lvl = 6; /* 6 = ERROR only; direct store avoids log_setlevel's own printf */
}
static void dbg(const char *fmt, ...)
{
    if (g_dbg < 0) {
        const char *e = getenv("RKMPP_SHIM_DEBUG");
        g_dbg = (e && e[0] == '1') ? 1 : 0;
    }
    if (!g_dbg) return;
    va_list ap; va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* buffer                                                              */
/* ------------------------------------------------------------------ */
typedef struct ShimGroup {
    int magic;
    MppBufferType type;
    MppBufferMode mode;
    int nbufs;
    size_t limit;
} ShimGroup;

typedef struct ShimBuf {
    int magic;
    int refcnt;
    int fd;
    void *ptr;
    size_t size;
    int index;
    size_t offset;
    int own_fd;
    int own_map;
    ShimGroup *grp;
} ShimBuf;

static void *shim_alloc_buf(size_t size, int *out_fd, int *own_fd)
{
    int fd = -1;
    void *ptr = MAP_FAILED;
    size = (size + 4095) & ~(size_t)4095;
    if (size == 0) size = 4096;
    int hfd = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
    if (hfd >= 0) {
        struct dma_heap_allocation_data data;
        memset(&data, 0, sizeof(data));
        data.len = size;
        data.fd_flags = O_RDWR | O_CLOEXEC;
        if (ioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &data) == 0) {
            fd = data.fd;
            ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (ptr != MAP_FAILED) {
                close(hfd);
                *out_fd = fd; *own_fd = 1;
                return ptr;
            }
            close(fd); fd = -1;
        }
        close(hfd);
    }
    fd = memfd_create("shimmpp", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, size) != 0) { close(fd); return NULL; }
    ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) { close(fd); return NULL; }
    *out_fd = fd; *own_fd = 1;
    return ptr;
}

MPP_RET mpp_buffer_group_get(MppBufferGroup *group, MppBufferType type,
                             MppBufferMode mode, const char *tag, const char *caller)
{
    ShimGroup *g = calloc(1, sizeof(*g));
    if (!g) return MPP_ERR_NOMEM;
    g->magic = SHIM_MAGIC; g->type = type; g->mode = mode;
    *group = (MppBufferGroup)g;
    dbg("[shim] group_get type=%d mode=%d -> %p\n", type, mode, (void *)g);
    return MPP_OK;
}

MPP_RET mpp_buffer_group_put(MppBufferGroup group)
{
    ShimGroup *g = (ShimGroup *)group;
    if (!g) return MPP_OK;
    free(g);
    return MPP_OK;
}

MPP_RET mpp_buffer_group_clear(MppBufferGroup group)
{
    (void)group; return MPP_OK;
}

MPP_RET mpp_buffer_group_limit_config(MppBufferGroup group, size_t size, RK_S32 count)
{
    ShimGroup *g = (ShimGroup *)group;
    if (g) { g->limit = size; (void)count; }
    return MPP_OK;
}

MPP_RET mpp_buffer_get_with_tag(MppBufferGroup group, MppBuffer *buffer, size_t size,
                                const char *tag, const char *caller)
{
    ShimBuf *b = calloc(1, sizeof(*b));
    if (!b) return MPP_ERR_NOMEM;
    b->magic = SHIM_MAGIC; b->refcnt = 1; b->size = size;
    b->fd = -1;
    b->ptr = shim_alloc_buf(size, &b->fd, &b->own_fd);
    if (!b->ptr) { free(b); return MPP_ERR_NOMEM; }
    b->grp = (ShimGroup *)group;
    *buffer = (MppBuffer)b;
    dbg("[shim] buffer_get size=%zu fd=%d ptr=%p\n", size, b->fd, b->ptr);
    return MPP_OK;
}

MPP_RET mpp_buffer_import_with_tag(MppBufferGroup group, MppBufferInfo *info,
                                   MppBuffer *buffer, const char *tag, const char *caller)
{
    ShimBuf *b = calloc(1, sizeof(*b));
    if (!b) return MPP_ERR_NOMEM;
    b->magic = SHIM_MAGIC; b->refcnt = 1;
    b->size = info->size;
    b->fd = info->fd;
    b->ptr = info->ptr;
    if (!b->ptr && info->fd >= 0 && info->size) {
        void *p = mmap(NULL, (info->size + 4095) & ~(size_t)4095, PROT_READ | PROT_WRITE,
                       MAP_SHARED, info->fd, 0);
        if (p != MAP_FAILED) { b->ptr = p; b->own_map = 1; }
    }
    if (buffer) *buffer = (MppBuffer)b;
    dbg("[shim] buffer_import fd=%d size=%zu ptr=%p\n", info->fd, info->size, b->ptr);
    return MPP_OK;
}

MPP_RET mpp_buffer_put_with_caller(MppBuffer buffer, const char *caller)
{
    ShimBuf *b = (ShimBuf *)buffer;
    if (!b) return MPP_OK;
    if (--b->refcnt > 0) return MPP_OK;
    if (b->own_map && b->ptr) munmap(b->ptr, (b->size + 4095) & ~(size_t)4095);
    if (b->own_fd && b->fd >= 0) close(b->fd);
    free(b);
    return MPP_OK;
}

void *mpp_buffer_get_ptr_with_caller(MppBuffer buffer, const char *caller)
{
    ShimBuf *b = (ShimBuf *)buffer;
    return b ? b->ptr : NULL;
}

int mpp_buffer_get_fd_with_caller(MppBuffer buffer, const char *caller)
{
    ShimBuf *b = (ShimBuf *)buffer;
    return b ? b->fd : -1;
}

size_t mpp_buffer_get_size_with_caller(MppBuffer buffer, const char *caller)
{
    ShimBuf *b = (ShimBuf *)buffer;
    return b ? b->size : 0;
}

int mpp_buffer_get_index_with_caller(MppBuffer buffer, const char *caller)
{
    ShimBuf *b = (ShimBuf *)buffer;
    return b ? b->index : -1;
}

MPP_RET mpp_buffer_set_index_with_caller(MppBuffer buffer, int index, const char *caller)
{
    ShimBuf *b = (ShimBuf *)buffer;
    if (b) b->index = index;
    return MPP_OK;
}

MPP_RET mpp_buffer_write_with_caller(MppBuffer buffer, size_t offset, void *data,
                                     size_t size, const char *caller)
{
    ShimBuf *b = (ShimBuf *)buffer;
    if (!b || !b->ptr || offset + size > b->size) return MPP_ERR_VALUE;
    memcpy((uint8_t *)b->ptr + offset, data, size);
    return MPP_OK;
}

MPP_RET mpp_buffer_sync_partial_end_f(MppBuffer buffer, RK_S32 ro, RK_U32 offset,
                                      RK_U32 length, const char *caller)
{
    (void)buffer; (void)ro; (void)offset; (void)length; (void)caller;
    return MPP_OK;
}

/* ------------------------------------------------------------------ */
/* meta                                                                */
/* ------------------------------------------------------------------ */
typedef struct ShimMeta {
    int magic;
    int n;
    struct { RK_U32 key; RK_S64 v; void *p; } kv[24];
} ShimMeta;

static ShimMeta *meta_new(void)
{
    ShimMeta *m = calloc(1, sizeof(*m));
    if (m) m->magic = SHIM_MAGIC;
    return m;
}

static void meta_set(ShimMeta *m, MppMetaKey key, RK_S64 v, void *p)
{
    if (!m) return;
    for (int i = 0; i < m->n; i++)
        if (m->kv[i].key == (RK_U32)key) { m->kv[i].v = v; m->kv[i].p = p; return; }
    if (m->n < 24) { m->kv[m->n].key = (RK_U32)key; m->kv[m->n].v = v; m->kv[m->n].p = p; m->n++; }
}

static int meta_get(ShimMeta *m, MppMetaKey key, RK_S64 *v, void **p)
{
    if (!m) return -1;
    for (int i = 0; i < m->n; i++)
        if (m->kv[i].key == (RK_U32)key) { if (v) *v = m->kv[i].v; if (p) *p = m->kv[i].p; return 0; }
    return -1;
}

MPP_RET mpp_meta_set_s32(MppMeta meta, MppMetaKey key, RK_S32 val)
{ meta_set((ShimMeta *)meta, key, val, NULL); return MPP_OK; }
MPP_RET mpp_meta_set_ptr(MppMeta meta, MppMetaKey key, void *val)
{ meta_set((ShimMeta *)meta, key, 0, val); return MPP_OK; }
MPP_RET mpp_meta_get_s32(MppMeta meta, MppMetaKey key, RK_S32 *val)
{
    RK_S64 v = 0;
    int r = meta_get((ShimMeta *)meta, key, &v, NULL);
    dbg("[shim] meta_get_s32 key=0x%x found=%d v=%lld\n", (unsigned)key, r == 0, (long long)v);
    if (r < 0) { if (val) *val = 0; return MPP_OK; }
    if (val) *val = (RK_S32)v;
    return MPP_OK;
}
MPP_RET mpp_meta_set_frame(MppMeta meta, MppMetaKey key, MppFrame frame)
{ meta_set((ShimMeta *)meta, key, 0, frame); return MPP_OK; }
MPP_RET mpp_meta_get_frame(MppMeta meta, MppMetaKey key, MppFrame *frame)
{ void *p = NULL; int r = meta_get((ShimMeta *)meta, key, NULL, &p); dbg("[shim] meta_get_frame key=0x%x found=%d\n", (unsigned)key, r == 0); if (r < 0) return MPP_ERR_VALUE; if (frame) *frame = (MppFrame)p; return MPP_OK; }
MPP_RET mpp_meta_set_packet(MppMeta meta, MppMetaKey key, MppPacket packet)
{ meta_set((ShimMeta *)meta, key, 0, packet); return MPP_OK; }
MPP_RET mpp_meta_get_packet(MppMeta meta, MppMetaKey key, MppPacket *packet)
{ void *p = NULL; int r = meta_get((ShimMeta *)meta, key, NULL, &p); dbg("[shim] meta_get_packet key=0x%x found=%d\n", (unsigned)key, r == 0); if (r < 0) return MPP_ERR_VALUE; if (packet) *packet = (MppPacket)p; return MPP_OK; }

/* ------------------------------------------------------------------ */
/* frame                                                               */
/* ------------------------------------------------------------------ */
typedef struct ShimFrame {
    int magic;
    int refcnt;
    int owns_buffer;
    RK_U32 width, height, hor_stride, ver_stride, hor_stride_pixel, fbc_hdr_stride;
    RK_U32 offset_x, offset_y, mode, discard, viewid, poc;
    RK_S64 pts, dts;
    RK_U32 errinfo, eos, info_change, thumbnail_en;
    size_t buf_size;
    MppBuffer buffer;
    MppMeta meta;
    MppFrameFormat fmt;
    MppFrameColorRange color_range;
    MppFrameColorPrimaries color_primaries;
    MppFrameColorTransferCharacteristic color_trc;
    MppFrameColorSpace colorspace;
    MppFrameChromaLocation chroma_location;
    MppFrameRational sar;
    MppFrameMasteringDisplayMetadata mastering;
    MppFrameContentLightMetadata content_light;
    MppFrameHdrDynamicMeta *hdr_dyn;
    int fmt_layout;
    RK_U32 fbc_uncompress, fbc_sparse;
} ShimFrame;

MPP_RET mpp_frame_init(MppFrame *frame)
{
    ShimFrame *f = calloc(1, sizeof(*f));
    if (!f) return MPP_ERR_NOMEM;
    f->magic = SHIM_MAGIC;
    f->refcnt = 1;
    f->color_range = MPP_FRAME_RANGE_MPEG;
    f->fmt = MPP_FMT_YUV420SP;
    f->meta = (MppMeta)meta_new();
    *frame = (MppFrame)f;
    return MPP_OK;
}

MPP_RET mpp_frame_deinit(MppFrame *frame)
{
    if (frame && *frame) {
        ShimFrame *f = (ShimFrame *)*frame;
        if (--f->refcnt <= 0) {
            if (f->owns_buffer && f->buffer) mpp_buffer_put_with_caller(f->buffer, "frame_deinit");
            if (f->meta) free(f->meta);
            free(f);
        }
        *frame = NULL;
    }
    return MPP_OK;
}

RK_U32 mpp_frame_get_width(const MppFrame frame) { return ((ShimFrame *)frame)->width; }
void mpp_frame_set_width(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->width = v; }
RK_U32 mpp_frame_get_height(const MppFrame frame) { return ((ShimFrame *)frame)->height; }
void mpp_frame_set_height(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->height = v; }
RK_U32 mpp_frame_get_hor_stride(const MppFrame frame) { return ((ShimFrame *)frame)->hor_stride; }
void mpp_frame_set_hor_stride(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->hor_stride = v; }
RK_U32 mpp_frame_get_ver_stride(const MppFrame frame) { return ((ShimFrame *)frame)->ver_stride; }
void mpp_frame_set_ver_stride(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->ver_stride = v; }
void mpp_frame_set_hor_stride_pixel(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->hor_stride_pixel = v; }
RK_U32 mpp_frame_get_hor_stride_pixel(const MppFrame frame) { return ((ShimFrame *)frame)->hor_stride_pixel; }
void mpp_frame_set_fbc_hdr_stride(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->fbc_hdr_stride = v; }
RK_U32 mpp_frame_get_fbc_hdr_stride(const MppFrame frame) { return ((ShimFrame *)frame)->fbc_hdr_stride; }
RK_U32 mpp_frame_get_offset_x(const MppFrame frame) { return ((ShimFrame *)frame)->offset_x; }
void mpp_frame_set_offset_x(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->offset_x = v; }
RK_U32 mpp_frame_get_offset_y(const MppFrame frame) { return ((ShimFrame *)frame)->offset_y; }
void mpp_frame_set_offset_y(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->offset_y = v; }
RK_U32 mpp_frame_get_mode(const MppFrame frame) { return ((ShimFrame *)frame)->mode; }
void mpp_frame_set_mode(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->mode = v; }
RK_U32 mpp_frame_get_discard(const MppFrame frame) { return ((ShimFrame *)frame)->discard; }
void mpp_frame_set_discard(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->discard = v; }
RK_U32 mpp_frame_get_viewid(const MppFrame frame) { return ((ShimFrame *)frame)->viewid; }
void mpp_frame_set_viewid(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->viewid = v; }
RK_U32 mpp_frame_get_poc(const MppFrame frame) { return ((ShimFrame *)frame)->poc; }
void mpp_frame_set_poc(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->poc = v; }
void mpp_frame_set_pts(MppFrame frame, RK_S64 v) { ((ShimFrame *)frame)->pts = v; }
RK_S64 mpp_frame_get_pts(const MppFrame frame) { return ((ShimFrame *)frame)->pts; }
void mpp_frame_set_dts(MppFrame frame, RK_S64 v) { ((ShimFrame *)frame)->dts = v; }
RK_S64 mpp_frame_get_dts(const MppFrame frame) { return ((ShimFrame *)frame)->dts; }
RK_U32 mpp_frame_get_errinfo(const MppFrame frame) { return ((ShimFrame *)frame)->errinfo; }
void mpp_frame_set_errinfo(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->errinfo = v; }
void mpp_frame_set_buf_size(MppFrame frame, size_t v) { ((ShimFrame *)frame)->buf_size = v; }
size_t mpp_frame_get_buf_size(const MppFrame frame) { return ((ShimFrame *)frame)->buf_size; }
void mpp_frame_set_thumbnail_en(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->thumbnail_en = v; }
RK_U32 mpp_frame_get_thumbnail_en(const MppFrame frame) { return ((ShimFrame *)frame)->thumbnail_en; }
RK_U32 mpp_frame_get_eos(const MppFrame frame) { return ((ShimFrame *)frame)->eos; }
void mpp_frame_set_eos(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->eos = v; }
RK_U32 mpp_frame_get_info_change(const MppFrame frame) { return ((ShimFrame *)frame)->info_change; }
void mpp_frame_set_info_change(MppFrame frame, RK_U32 v) { ((ShimFrame *)frame)->info_change = v; }
void mpp_frame_set_buffer(MppFrame frame, MppBuffer buffer) { ((ShimFrame *)frame)->buffer = buffer; }
MppBuffer mpp_frame_get_buffer(const MppFrame frame) { return ((ShimFrame *)frame)->buffer; }
MppMeta mpp_frame_get_meta(const MppFrame frame) { return ((ShimFrame *)frame)->meta; }
void mpp_frame_set_meta(MppFrame frame, MppMeta meta) { ((ShimFrame *)frame)->meta = meta; }
void mpp_frame_set_color_range(MppFrame frame, MppFrameColorRange v) { ((ShimFrame *)frame)->color_range = v; }
MppFrameColorRange mpp_frame_get_color_range(const MppFrame frame) { return ((ShimFrame *)frame)->color_range; }
void mpp_frame_set_color_primaries(MppFrame frame, MppFrameColorPrimaries v) { ((ShimFrame *)frame)->color_primaries = v; }
MppFrameColorPrimaries mpp_frame_get_color_primaries(const MppFrame frame) { return ((ShimFrame *)frame)->color_primaries; }
void mpp_frame_set_color_trc(MppFrame frame, MppFrameColorTransferCharacteristic v) { ((ShimFrame *)frame)->color_trc = v; }
MppFrameColorTransferCharacteristic mpp_frame_get_color_trc(const MppFrame frame) { return ((ShimFrame *)frame)->color_trc; }
void mpp_frame_set_colorspace(MppFrame frame, MppFrameColorSpace v) { ((ShimFrame *)frame)->colorspace = v; }
MppFrameColorSpace mpp_frame_get_colorspace(const MppFrame frame) { return ((ShimFrame *)frame)->colorspace; }
void mpp_frame_set_chroma_location(MppFrame frame, MppFrameChromaLocation v) { ((ShimFrame *)frame)->chroma_location = v; }
MppFrameChromaLocation mpp_frame_get_chroma_location(const MppFrame frame) { return ((ShimFrame *)frame)->chroma_location; }
void mpp_frame_set_fmt(MppFrame frame, MppFrameFormat v) { ((ShimFrame *)frame)->fmt = v; }
MppFrameFormat mpp_frame_get_fmt(const MppFrame frame) { return ((ShimFrame *)frame)->fmt; }
void mpp_frame_set_sar(MppFrame frame, MppFrameRational v) { ((ShimFrame *)frame)->sar = v; }
MppFrameRational mpp_frame_get_sar(const MppFrame frame) { return ((ShimFrame *)frame)->sar; }
void mpp_frame_set_mastering_display(MppFrame frame, MppFrameMasteringDisplayMetadata v) { ((ShimFrame *)frame)->mastering = v; }
MppFrameMasteringDisplayMetadata mpp_frame_get_mastering_display(const MppFrame frame) { return ((ShimFrame *)frame)->mastering; }
void mpp_frame_set_content_light(MppFrame frame, MppFrameContentLightMetadata v) { ((ShimFrame *)frame)->content_light = v; }
MppFrameContentLightMetadata mpp_frame_get_content_light(const MppFrame frame) { return ((ShimFrame *)frame)->content_light; }
void mpp_frame_set_hdr_dynamic_meta(MppFrame frame, MppFrameHdrDynamicMeta *v) { ((ShimFrame *)frame)->hdr_dyn = v; }
MppFrameHdrDynamicMeta *mpp_frame_get_hdr_dynamic_meta(const MppFrame frame) { return ((ShimFrame *)frame)->hdr_dyn; }

/* ------------------------------------------------------------------ */
/* packet                                                              */
/* ------------------------------------------------------------------ */
typedef struct ShimPacket {
    int magic;
    int own_data;
    uint8_t *data;
    size_t size;
    uint8_t *pos;
    size_t length;
    RK_S64 pts, dts;
    RK_U32 flag, eos, extra;
    MppBuffer buffer;
    MppMeta meta;
} ShimPacket;

MPP_RET mpp_packet_init(MppPacket *packet, void *data, size_t size)
{
    ShimPacket *p = calloc(1, sizeof(*p));
    if (!p) return MPP_ERR_NOMEM;
    p->magic = SHIM_MAGIC;
    p->data = data; p->pos = data; p->size = size; p->length = size;
    *packet = (MppPacket)p;
    return MPP_OK;
}

MPP_RET mpp_packet_init_with_buffer(MppPacket *packet, MppBuffer buffer)
{
    ShimBuf *b = (ShimBuf *)buffer;
    ShimPacket *p = calloc(1, sizeof(*p));
    if (!p) return MPP_ERR_NOMEM;
    p->magic = SHIM_MAGIC;
    p->data = b ? b->ptr : NULL; p->pos = p->data;
    p->size = b ? b->size : 0; p->length = 0;
    p->buffer = buffer;
    *packet = (MppPacket)p;
    return MPP_OK;
}

MPP_RET mpp_packet_deinit(MppPacket *packet)
{
    if (packet && *packet) {
        ShimPacket *p = (ShimPacket *)*packet;
        if (p->own_data) free(p->data);
        free(p);
        *packet = NULL;
    }
    return MPP_OK;
}

void mpp_packet_set_data(MppPacket packet, void *data) { ((ShimPacket *)packet)->data = data; }
void mpp_packet_set_size(MppPacket packet, size_t size) { ((ShimPacket *)packet)->size = size; }
void mpp_packet_set_pos(MppPacket packet, void *pos) { ((ShimPacket *)packet)->pos = pos; }
void mpp_packet_set_length(MppPacket packet, size_t size) { ((ShimPacket *)packet)->length = size; }
void *mpp_packet_get_data(const MppPacket packet) { return ((ShimPacket *)packet)->data; }
void *mpp_packet_get_pos(const MppPacket packet) { return ((ShimPacket *)packet)->pos; }
size_t mpp_packet_get_size(const MppPacket packet) { return ((ShimPacket *)packet)->size; }
size_t mpp_packet_get_length(const MppPacket packet) { return ((ShimPacket *)packet)->length; }
void mpp_packet_set_pts(MppPacket packet, RK_S64 pts) { ((ShimPacket *)packet)->pts = pts; }
RK_S64 mpp_packet_get_pts(const MppPacket packet) { return ((ShimPacket *)packet)->pts; }
void mpp_packet_set_dts(MppPacket packet, RK_S64 dts) { ((ShimPacket *)packet)->dts = dts; }
RK_S64 mpp_packet_get_dts(const MppPacket packet) { return ((ShimPacket *)packet)->dts; }
void mpp_packet_set_flag(MppPacket packet, RK_U32 flag) { ((ShimPacket *)packet)->flag = flag; }
RK_U32 mpp_packet_get_flag(const MppPacket packet) { return ((ShimPacket *)packet)->flag; }
MPP_RET mpp_packet_set_eos(MppPacket packet) { ((ShimPacket *)packet)->eos = 1; return MPP_OK; }
MPP_RET mpp_packet_clr_eos(MppPacket packet) { ((ShimPacket *)packet)->eos = 0; return MPP_OK; }
RK_U32 mpp_packet_get_eos(MppPacket packet) { return ((ShimPacket *)packet)->eos; }
void mpp_packet_set_buffer(MppPacket packet, MppBuffer buffer) { ((ShimPacket *)packet)->buffer = buffer; }
MppBuffer mpp_packet_get_buffer(const MppPacket packet) { return ((ShimPacket *)packet)->buffer; }
RK_S32 mpp_packet_has_meta(const MppPacket packet) { return ((ShimPacket *)packet)->meta ? 1 : 0; }
MppMeta mpp_packet_get_meta(const MppPacket packet)
{
    ShimPacket *p = (ShimPacket *)packet;
    if (!p->meta) p->meta = (MppMeta)meta_new();
    return p->meta;
}

/* ------------------------------------------------------------------ */
/* encoder config                                                      */
/* ------------------------------------------------------------------ */
typedef struct ShimEncCfg {
    int magic;
    int width, height, hor_stride, ver_stride, fmt;
    int colorspace, colorprim, colortrc, colorrange;
    int fps_in_num, fps_in_denom, fps_out_num, fps_out_denom;
    int gop, rc_mode;
    int bps_target, bps_max, bps_min, stats_time;
    int qp_init, qp_min, qp_max, qp_min_i, qp_max_i;
    int profile, level;
    int header_mode;
} ShimEncCfg;

MPP_RET mpp_enc_cfg_init(MppEncCfg *cfg)
{
    ShimEncCfg *c = calloc(1, sizeof(*c));
    if (!c) return MPP_ERR_NOMEM;
    c->magic = SHIM_MAGIC;
    c->fps_in_num = 30; c->fps_in_denom = 1; c->fps_out_num = 30; c->fps_out_denom = 1;
    c->gop = 60; c->bps_target = 2000000; c->rc_mode = 0;
    c->qp_init = 26; c->qp_min = 10; c->qp_max = 51; c->qp_min_i = 10; c->qp_max_i = 51;
    c->fmt = 0;
    *cfg = (MppEncCfg)c;
    return MPP_OK;
}

MPP_RET mpp_enc_cfg_deinit(MppEncCfg cfg)
{
    free(cfg);
    return MPP_OK;
}

static int cfg_set(ShimEncCfg *c, const char *name, RK_S32 v)
{
    if (!c || !name) return -1;
    dbg("[shim] cfg_set %s = %d\n", name, v);
    if (!strcmp(name, "prep:width")) c->width = v;
    else if (!strcmp(name, "prep:height")) c->height = v;
    else if (!strcmp(name, "prep:hor_stride")) c->hor_stride = v;
    else if (!strcmp(name, "prep:ver_stride")) c->ver_stride = v;
    else if (!strcmp(name, "prep:format")) c->fmt = v;
    else if (!strcmp(name, "prep:colorspace")) c->colorspace = v;
    else if (!strcmp(name, "prep:colorprim")) c->colorprim = v;
    else if (!strcmp(name, "prep:colortrc")) c->colortrc = v;
    else if (!strcmp(name, "prep:colorrange")) c->colorrange = v;
    else if (!strcmp(name, "rc:fps_in_num")) c->fps_in_num = v;
    else if (!strcmp(name, "rc:fps_in_denom")) c->fps_in_denom = v;
    else if (!strcmp(name, "rc:fps_out_num")) c->fps_out_num = v;
    else if (!strcmp(name, "rc:fps_out_denom")) c->fps_out_denom = v;
    else if (!strcmp(name, "rc:gop")) c->gop = v;
    else if (!strcmp(name, "rc:mode")) c->rc_mode = v;
    else if (!strcmp(name, "rc:bps_target")) c->bps_target = v;
    else if (!strcmp(name, "rc:bps_max")) c->bps_max = v;
    else if (!strcmp(name, "rc:bps_min")) c->bps_min = v;
    else if (!strcmp(name, "rc:stats_time")) c->stats_time = v;
    else if (!strcmp(name, "rc:qp_init")) c->qp_init = v;
    else if (!strcmp(name, "rc:qp_min")) c->qp_min = v;
    else if (!strcmp(name, "rc:qp_max")) c->qp_max = v;
    else if (!strcmp(name, "rc:qp_min_i")) c->qp_min_i = v;
    else if (!strcmp(name, "rc:qp_max_i")) c->qp_max_i = v;
    else if (!strcmp(name, "h264:profile") || !strcmp(name, "h265:profile")) c->profile = v;
    else if (!strcmp(name, "h264:level") || !strcmp(name, "h265:level")) c->level = v;
    else dbg("[shim] cfg_set unknown key %s = %d\n", name, v);
    return 0;
}

MPP_RET mpp_enc_cfg_set_s32(MppEncCfg cfg, const char *name, RK_S32 val)
{ cfg_set((ShimEncCfg *)cfg, name, val); return MPP_OK; }
MPP_RET mpp_enc_cfg_set_u32(MppEncCfg cfg, const char *name, RK_U32 val)
{ cfg_set((ShimEncCfg *)cfg, name, (RK_S32)val); return MPP_OK; }

/* ------------------------------------------------------------------ */
/* context + encoder backend                                           */
/* ------------------------------------------------------------------ */
typedef struct ShimCtx {
    int magic;
    MppApi api;
    int type;      /* MPP_CTX_DEC / MPP_CTX_ENC */
    int coding;    /* MPP_VIDEO_CodingAVC / HEVC / MJPEG */
    int inited;
    ShimEncCfg cfg;
    int cfg_valid;
    int dirty;
    int header_mode;

    VideoEncoder *venc;
    int venc_w, venc_h, venc_stride, venc_vstride;
    VencHeaderData hdr;
    uint8_t *hdr_buf;
    int hdr_len;
    int frame_idx;
    int eos_pending;
    int eos_sent;
    int intra_period;
    MppFrame pending_frame;

    /* decoder (CedarX libvdecoder) */
    VideoDecoder *vdec;
    int dec_inited;
    MppBufferGroup dec_group;
    ShimFrame *dec_q[32];
    int dec_qh, dec_qn;
    int dec_info_sent;
    int dec_pending_eos, dec_eos_sent;
    uint8_t *dec_prefix;
    int dec_prefix_len, dec_prefix_cap;
} ShimCtx;

static int has_startcode(const uint8_t *p, size_t n)
{
    return (n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) ||
           (n >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1);
}

/* write annex-b buffer, optionally stripping parameter sets (h264: 7/8, h265: 32/33/34) */
static size_t filter_nal(const uint8_t *src, size_t n, int coding, int drop_ps,
                         uint8_t *dst, size_t cap)
{
    size_t out = 0;
    size_t i = 0;
    if (!has_startcode(src, n)) {
        size_t c = n < cap ? n : cap;
        memcpy(dst, src, c);
        return c;
    }
    while (i + 3 <= n) {
        size_t sc_len = 0;
        if (i + 4 <= n && src[i] == 0 && src[i+1] == 0 && src[i+2] == 0 && src[i+3] == 1) sc_len = 4;
        else if (src[i] == 0 && src[i+1] == 0 && src[i+2] == 1) sc_len = 3;
        else { i++; continue; }
        size_t nal_start = i + sc_len;
        if (nal_start >= n) break;
        /* find next start code (or end of buffer) */
        size_t j = nal_start;
        while (j < n) {
            if (j + 4 <= n && src[j] == 0 && src[j+1] == 0 && src[j+2] == 0 && src[j+3] == 1) break;
            if (j + 3 <= n && src[j] == 0 && src[j+1] == 0 && src[j+2] == 1) break;
            j++;
        }
        size_t nal_len = j - nal_start;
        int drop = 0;
        if (drop_ps && nal_len > 0) {
            if (coding == MPP_VIDEO_CodingAVC) {
                int t = src[nal_start] & 0x1f;
                if (t == 7 || t == 8) drop = 1;
            } else if (coding == MPP_VIDEO_CodingHEVC) {
                int t = (src[nal_start] >> 1) & 0x3f;
                if (t == 32 || t == 33 || t == 34) drop = 1;
            }
        }
        if (!drop) {
            size_t need = sc_len + nal_len;
            if (out + need <= cap) {
                memcpy(dst + out, src + i, need);
                out += need;
            }
        }
        i = j;
    }
    return out;
}

static void enc_destroy(ShimCtx *c)
{
    if (c->pending_frame) { MppFrame tmp = c->pending_frame; mpp_frame_deinit(&tmp); c->pending_frame = NULL; }
    if (c->venc) {
        /* vencoderdemo only calls VideoEncDestroy(); UnInit/Release double-free inside CedarX */
        VideoEncDestroy(c->venc);
        c->venc = NULL;
    }
    c->inited = 0;
}

static int enc_init(ShimCtx *c)
{
    ShimEncCfg *cfg = &c->cfg;
    int w = cfg->width ? cfg->width : 1920;
    int h = cfg->height ? cfg->height : 1080;
    int stride = cfg->hor_stride ? cfg->hor_stride : ((w + 15) & ~15);
    int vstride = cfg->ver_stride ? cfg->ver_stride : ((h + 15) & ~15);
    VENC_CODEC_TYPE ct;

    if (c->coding == MPP_VIDEO_CodingAVC) ct = VENC_CODEC_H264;
    else if (c->coding == MPP_VIDEO_CodingHEVC) ct = VENC_CODEC_H265;
    else if (c->coding == MPP_VIDEO_CodingMJPEG) ct = VENC_CODEC_JPEG;
    else return -1;

    enc_destroy(c);

    c->venc = VideoEncCreate(ct);
    quiet_cedar_logs();
    if (!c->venc) { dbg("[shim] VideoEncCreate failed\n"); return -1; }

    int bitrate = cfg->bps_target > 0 ? cfg->bps_target : 2000000;
    int fps = (cfg->fps_in_denom > 0) ? cfg->fps_in_num / cfg->fps_in_denom : 30;
    if (fps <= 0) fps = 30;
    int gop = cfg->gop > 0 ? cfg->gop : 60;
    int h_al = vstride;
    int ret;
    if (h_al < ((h + 15) & ~15)) h_al = (h + 15) & ~15;
    dbg("[shim] enc_init w=%d h=%d stride=%d vstride=%d h_al=%d cfg_vs=%d\n", w, h, stride, vstride, h_al, cfg->ver_stride);

    VencBaseConfig base;
    memset(&base, 0, sizeof(base));
    base.bEncH264Nalu = 0;
    base.nInputWidth = w;
    base.nInputHeight = h;
    base.nDstWidth = w;
    base.nDstHeight = h;
    base.nStride = stride;
    base.eInputFormat = VENC_PIXEL_YUV420SP;
    base.memops = MemAdapterGetOpsS();

    /* CedarX expects most parameters BEFORE VideoEncInit (see vencoderdemo) */
    {
        VencProductModeInfo pmi;
        memset(&pmi, 0, sizeof(pmi));
        pmi.nFrameRate = 1000;
        VideoEncSetParameter(c->venc, VENC_IndexParamProductCase, &pmi);
        int zero = 0;
        VideoEncSetParameter(c->venc, VENC_IndexParamIsNightCaseFlag, &zero);
        VideoEncSetParameter(c->venc, (VENC_INDEXTYPE)0x3f000002, &zero);
    }

    if (ct == VENC_CODEC_H264) {
        VencH264Param p;
        memset(&p, 0, sizeof(p));
        p.sProfileLevel.nProfile = VENC_H264ProfileHigh;
        p.sProfileLevel.nLevel = VENC_H264Level51;
        p.bEntropyCodingCABAC = 1;
        p.sQPRange.nMaxqp = cfg->qp_max > 0 ? cfg->qp_max : 50;
        p.sQPRange.nMinqp = cfg->qp_min > 0 ? cfg->qp_min : 10;
        p.sQPRange.nMaxPqp = cfg->qp_max > 0 ? cfg->qp_max : 50;
        p.sQPRange.nMinPqp = cfg->qp_min > 0 ? cfg->qp_min : 10;
        p.sQPRange.nQpInit = cfg->qp_init > 0 ? cfg->qp_init : 30;
        p.sQPRange.bEnMbQpLimit = 0;
        p.nFramerate = fps;
        p.nSrcFramerate = 0;
        p.nBitrate = bitrate / 1000;
        p.nMaxKeyInterval = gop;
        p.nCodingMode = 0;
        ret = VideoEncSetParameter(c->venc, VENC_IndexParamH264Param, &p);
        dbg("[shim] set H264Param -> %d (w=%d h=%d stride=%d fps=%d gop=%d kbps=%d)\n",
            ret, w, h, stride, fps, gop, bitrate / 1000);
        VencH264VideoSignal vs;
        memset(&vs, 0, sizeof(vs));
        vs.video_format = DEFAULT;
        VideoEncSetParameter(c->venc, VENC_IndexParamH264VideoSignal, &vs);
    } else if (ct == VENC_CODEC_H265) {
        VencH265Param p;
        memset(&p, 0, sizeof(p));
        p.sProfileLevel.nProfile = VENC_H265ProfileMain;
        p.sProfileLevel.nLevel = VENC_H265LevelDefault;
        p.sQPRange.nMinqp = cfg->qp_min > 0 ? cfg->qp_min : 10;
        p.sQPRange.nMaxqp = cfg->qp_max > 0 ? cfg->qp_max : 51;
        p.sQPRange.nQpInit = cfg->qp_init > 0 ? cfg->qp_init : 30;
        p.nFramerate = fps;
        p.nSrcFramerate = 0;
        p.nBitrate = bitrate / 1000;
        p.nIntraPeriod = gop;
        p.nGopSize = 1;
        p.nQPInit = cfg->qp_init > 0 ? cfg->qp_init : 30;
        p.sRcParam.eRcMode = AW_VBR;
        p.sRcParam.uStatTime = 1;
        p.sRcParam.nMaxReEncodeTimes = 1;
        p.sRcParam.sVbrParam.uMaxBitRate = bitrate;
        p.sRcParam.sVbrParam.nQuality = 10;
        ret = VideoEncSetParameter(c->venc, VENC_IndexParamH265Param, &p);
        dbg("[shim] set H265Param -> %d\n", ret);
    } else {
        int q = 85;
        VideoEncSetParameter(c->venc, VENC_IndexParamJpegQuality, &q);
    }

    ret = VideoEncInit(c->venc, &base);
    quiet_cedar_logs();
    dbg("[shim] VideoEncInit %dx%d stride=%d -> %d\n", w, h, stride, ret);
    if (ret != 0) { VideoEncDestroy(c->venc); c->venc = NULL; return -1; }

    /* header (SPS/PPS or VPS/SPS/PPS) */
    VencHeaderData hd;
    memset(&hd, 0, sizeof(hd));
    int hidx = (ct == VENC_CODEC_H264) ? VENC_IndexParamH264SPSPPS : VENC_IndexParamH265Header;
    ret = VideoEncGetParameter(c->venc, hidx, &hd);
    dbg("[shim] get header idx=0x%x -> %d len=%u\n", hidx, ret, hd.nLength);
    if (ret == 0 && hd.nLength > 0 && hd.pBuffer) {
        free(c->hdr_buf);
        c->hdr_buf = malloc(hd.nLength);
        memcpy(c->hdr_buf, hd.pBuffer, hd.nLength);
        c->hdr_len = hd.nLength;
    }

    VencAllocateBufferParam abp;
    memset(&abp, 0, sizeof(abp));
    abp.nBufferNum = 1;
    abp.nSizeY = stride * h_al;
    abp.nSizeC = stride * h_al / 2;
    ret = AllocInputBuffer(c->venc, &abp);
    dbg("[shim] AllocInputBuffer -> %d (sizeY=%u sizeC=%u)\n", ret, abp.nSizeY, abp.nSizeC);

    c->venc_w = w; c->venc_h = h; c->venc_stride = stride; c->venc_vstride = h_al;
    c->inited = 1;
    c->frame_idx = 0;
    c->intra_period = gop;
    c->eos_pending = 0; c->eos_sent = 0;
    c->dirty = 0;
    return 0;
}

static MPP_RET enc_put_frame(ShimCtx *c, MppFrame frame)
{
    ShimFrame *f = (ShimFrame *)frame;
    if (!c->inited || c->dirty) {
        if (enc_init(c) != 0) return MPP_ERR_UNKNOW;
    }
    if (!f) return MPP_ERR_VALUE;
    if (f->eos || !f->buffer) {
        c->eos_pending = 1;
        return MPP_OK;
    }
    if (c->pending_frame) { MppFrame tmp = c->pending_frame; mpp_frame_deinit(&tmp); c->pending_frame = NULL; }
    f->refcnt++;
    c->pending_frame = frame;
    ShimBuf *b = (ShimBuf *)f->buffer;
    if (!b || !b->ptr) return MPP_ERR_VALUE;

    int hs = f->hor_stride ? f->hor_stride : c->venc_stride;
    int vs = f->ver_stride ? f->ver_stride : c->venc_vstride;
    int stride = c->venc_stride;

    VencInputBuffer in;
    memset(&in, 0, sizeof(in));
    int ret = GetOneAllocInputBuffer(c->venc, &in);
    if (ret != 0) { dbg("[shim] GetOneAllocInputBuffer -> %d\n", ret); return MPP_ERR_UNKNOW; }

    const uint8_t *src = (const uint8_t *)b->ptr;
    if (f->fmt == MPP_FMT_YUV420P) {
        int cw = hs / 2, ch = vs / 2;
        for (int y = 0; y < vs && y < c->venc_vstride; y++)
            memcpy(in.pAddrVirY + y * stride, src + y * hs, hs < stride ? hs : stride);
        const uint8_t *u = src + hs * vs;
        const uint8_t *v = u + cw * ch;
        for (int y = 0; y < ch; y++) {
            memcpy(in.pAddrVirC + y * stride, u + y * cw, cw);
            memcpy(in.pAddrVirC + (ch + y) * stride, v + y * cw, cw);
        }
    } else {
        /* NV12 */
        int ysz = hs * vs;
        for (int y = 0; y < vs && y < c->venc_vstride; y++)
            memcpy(in.pAddrVirY + y * stride, src + y * hs, hs < stride ? hs : stride);
        for (int y = 0; y < vs / 2; y++)
            memcpy(in.pAddrVirC + y * stride, src + ysz + y * hs, hs < stride ? hs : stride);
    }

    c->frame_idx++;
    in.nFlag = 0;
    FlushCacheAllocInputBuffer(c->venc, &in);
    in.nPts = f->pts;
    AddOneInputBuffer(c->venc, &in);
    ret = VideoEncodeOneFrame(c->venc);
    AlreadyUsedInputBuffer(c->venc, &in);
    ReturnOneAllocInputBuffer(c->venc, &in);
    dbg("[shim] encode frame %d %dx%d hs=%d vs=%d fmt=%d -> %d\n",
        (int)in.nID, f->width, f->height, hs, vs, f->fmt, ret);
    return (ret == 0) ? MPP_OK : MPP_ERR_UNKNOW;
}

static MPP_RET enc_get_packet(ShimCtx *c, MppPacket *packet)
{
    *packet = NULL;
    if (!c->inited) return MPP_OK;

    VencOutputBuffer ob;
    memset(&ob, 0, sizeof(ob));
    int ret = GetOneBitstreamFrame(c->venc, &ob);
    if (ret != 0) {
        if (c->eos_pending && !c->eos_sent) {
            ShimPacket *p = calloc(1, sizeof(*p));
            p->magic = SHIM_MAGIC;
            p->eos = 1;
            c->eos_sent = 1;
            *packet = (MppPacket)p;
            dbg("[shim] emit eos packet\n");
        }
        return MPP_OK;
    }

    size_t total = ob.nSize0 + ob.nSize1 + ob.nSize2 + ob.nExSize0 + ob.nExSize1;
    uint8_t *raw = malloc(total + 64);
    size_t rawlen = 0;
    if (ob.nSize0 && ob.pData0) { memcpy(raw + rawlen, ob.pData0, ob.nSize0); rawlen += ob.nSize0; }
    if (ob.nSize1 && ob.pData1) { memcpy(raw + rawlen, ob.pData1, ob.nSize1); rawlen += ob.nSize1; }
    if (ob.nSize2 && ob.pData2) { memcpy(raw + rawlen, ob.pData2, ob.nSize2); rawlen += ob.nSize2; }
    if (ob.nExSize0 && ob.pExData0) { memcpy(raw + rawlen, ob.pExData0, ob.nExSize0); rawlen += ob.nExSize0; }
    if (ob.nExSize1 && ob.pExData1) { memcpy(raw + rawlen, ob.pExData1, ob.nExSize1); rawlen += ob.nExSize1; }

    int is_intra = 1;
    if (rawlen > 4) {
        if (c->coding == MPP_VIDEO_CodingAVC) {
            /* check if first VCL nal is IDR (type 5) */
            for (size_t i = 0; i + 4 < rawlen; i++) {
                if (raw[i] == 0 && raw[i+1] == 0 && raw[i+2] == 1) {
                    int t = raw[i+3] & 0x1f;
                    if (t == 1 || t == 5) { is_intra = (t == 5); break; }
                }
            }
        } else if (c->coding == MPP_VIDEO_CodingHEVC) {
            for (size_t i = 0; i + 4 < rawlen; i++) {
                if (raw[i] == 0 && raw[i+1] == 0 && raw[i+2] == 1) {
                    int t = (raw[i+3] >> 1) & 0x3f;
                    if (t < 32) { is_intra = (t == 19 || t == 20 || t == 21); break; }
                }
            }
        }
    }

    uint8_t *out = malloc(rawlen + c->hdr_len + 64);
    size_t outlen = 0;
    if (is_intra && c->hdr_len > 0 && c->header_mode == MPP_ENC_HEADER_MODE_EACH_IDR) {
        memcpy(out, c->hdr_buf, c->hdr_len);
        outlen += c->hdr_len;
    }
    /* always strip in-band parameter sets: header is provided via extradata / prepended above */
    outlen += filter_nal(raw, rawlen, c->coding, 1, out + outlen, rawlen + 64);
    free(raw);
    dbg("[shim] packet out=%zu (raw=%zu) intra=%d pts=%lld sliceType=%u sizes=%u/%u/%u/%u\n",
        outlen, rawlen, is_intra, (long long)ob.nPts, ob.frame_info.sliceType,
        ob.nSize0, ob.nSize1, ob.nSize2, ob.nExSize0);

    ShimPacket *p = calloc(1, sizeof(*p));
    p->magic = SHIM_MAGIC;
    p->own_data = 1;
    p->data = out; p->pos = out; p->size = outlen; p->length = outlen;
    p->pts = ob.nPts;
    p->meta = (MppMeta)meta_new();
    meta_set((ShimMeta *)p->meta, KEY_OUTPUT_INTRA, is_intra, NULL);
    if (c->pending_frame) meta_set((ShimMeta *)p->meta, KEY_INPUT_FRAME, 0, c->pending_frame);
    meta_set((ShimMeta *)p->meta, KEY_ENC_AVERAGE_QP, ob.frame_info.avQp ? ob.frame_info.avQp : 26, NULL);
    meta_set((ShimMeta *)p->meta, KEY_ENC_START_QP, ob.frame_info.CurrQp ? ob.frame_info.CurrQp : 26, NULL);
    *packet = (MppPacket)p;
    FreeOneBitStreamFrame(c->venc, &ob);
    return MPP_OK;
}


/* ------------------------------------------------------------------ */
/* decoder (MPP decode -> CedarX libvdecoder)                          */
/* ------------------------------------------------------------------ */
typedef struct { int off, len, has_vcl; } AuSpan;
static int g_vd_plugin_added = 0;

static int dec_init(ShimCtx *c)
{
    if (c->dec_inited) return 0;
    quiet_cedar_logs();
    if (!g_vd_plugin_added) { AddVDPlugin(); g_vd_plugin_added = 1; }
    c->vdec = CreateVideoDecoder();
    if (!c->vdec) return -1;
    VideoStreamInfo info;
    memset(&info, 0, sizeof(info));
    if (c->coding == MPP_VIDEO_CodingAVC) info.eCodecFormat = VIDEO_CODEC_FORMAT_H264;
    else if (c->coding == MPP_VIDEO_CodingHEVC) info.eCodecFormat = VIDEO_CODEC_FORMAT_H265;
    else if (c->coding == MPP_VIDEO_CodingMJPEG) info.eCodecFormat = VIDEO_CODEC_FORMAT_MJPEG;
    else { DestroyVideoDecoder(c->vdec); c->vdec = NULL; return -1; }
    info.nWidth = 0; info.nHeight = 0; info.nFrameRate = 30; info.nFrameDuration = 33;
    info.bIsFramePackage = 0;
    VConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.memops = MemAdapterGetOpsS();
    int r = InitializeVideoDecoder(c->vdec, &info, &cfg);
    quiet_cedar_logs();
    dbg("[shim] dec_init coding=%d -> %d\n", c->coding, r);
    if (r != 0) { DestroyVideoDecoder(c->vdec); c->vdec = NULL; return -1; }
    c->dec_inited = 1;
    c->dec_info_sent = 0; c->dec_pending_eos = 0; c->dec_eos_sent = 0;
    c->dec_qh = c->dec_qn = 0;
    c->dec_prefix_len = 0;
    return 0;
}

static void dec_destroy(ShimCtx *c)
{
    while (c->dec_qn > 0) {
        MppFrame f = (MppFrame)c->dec_q[c->dec_qh];
        mpp_frame_deinit(&f);
        c->dec_qh = (c->dec_qh + 1) & 31;
        c->dec_qn--;
    }
    if (c->vdec) { DestroyVideoDecoder(c->vdec); c->vdec = NULL; }
    c->dec_inited = 0;
    c->dec_prefix_len = 0;
}

static int dec_emit_frame(ShimCtx *c, VideoPicture *pic)
{
    int w = pic->nWidth, h = pic->nHeight;
    if (w <= 0 || h <= 0) return -1;
    int hs = (w + 15) & ~15;
    if (pic->nLineStride >= hs) hs = pic->nLineStride;
    int vs = (h + 15) & ~15;
    size_t need = (size_t)hs * vs * 3 / 2;
    MppBuffer mb = NULL;
    if (mpp_buffer_get_with_tag(c->dec_group, &mb, need, "dec", "dec") != MPP_OK || !mb) return -1;
    ShimBuf *b = (ShimBuf *)mb;
    uint8_t *dst = (uint8_t *)b->ptr;
    const uint8_t *sy = (const uint8_t *)pic->pData0;
    const uint8_t *sv = (const uint8_t *)pic->pData1;  /* CedarX planar: pData1 = V, pData2 = U */
    const uint8_t *su = (const uint8_t *)pic->pData2;
    int sstride = pic->nLineStride;
    int cstride = sstride / 2;
    int n = w < hs ? w : hs;
    for (int y = 0; y < h && y < vs; y++)
        memcpy(dst + (size_t)y * hs, sy + (size_t)y * sstride, n);
    uint8_t *duv = dst + (size_t)hs * vs;
    int cw = w / 2, ch = h / 2;
    for (int y = 0; y < ch; y++) {
        const uint8_t *pu = su + (size_t)y * cstride;
        const uint8_t *pv = sv + (size_t)y * cstride;
        uint8_t *d = duv + (size_t)y * hs;
        for (int x = 0; x < cw; x++) { d[2 * x] = pu[x]; d[2 * x + 1] = pv[x]; }
    }
    ShimFrame *f = calloc(1, sizeof(*f));
    if (!f) { mpp_buffer_put_with_caller(mb, "dec"); return -1; }
    f->magic = SHIM_MAGIC; f->refcnt = 1; f->owns_buffer = 1;
    f->width = w; f->height = h; f->hor_stride = hs; f->ver_stride = vs;
    f->fmt = MPP_FMT_YUV420SP;
    f->pts = pic->nPts;
    f->buffer = mb;
    f->color_range = ((int)pic->video_full_range_flag == 1) ? MPP_FRAME_RANGE_JPEG : MPP_FRAME_RANGE_MPEG;
    f->colorspace = (MppFrameColorSpace)(pic->matrix_coeffs ? (int)pic->matrix_coeffs : 2);
    f->color_trc = (MppFrameColorTransferCharacteristic)((int)pic->transfer_characteristics ? (int)pic->transfer_characteristics : 2);
    f->color_primaries = (MppFrameColorPrimaries)((int)pic->colour_primaries ? (int)pic->colour_primaries : 2);
    f->meta = (MppMeta)meta_new();
    if (c->dec_qn >= 32) { mpp_frame_deinit((MppFrame *)&f); return -1; }
    c->dec_q[(c->dec_qh + c->dec_qn) & 31] = f;
    c->dec_qn++;
    dbg("[shim] dec emit frame %dx%d pts=%lld qn=%d\n", w, h, (long long)f->pts, c->dec_qn);
    return 0;
}

static int dec_submit_au(ShimCtx *c, const uint8_t *data, int len, int64_t pts)
{
    int off = 0, first = 1;
    while (off < len) {
        int want = len - off;
        char *buf = NULL; int bsize = 0, rsize = 0; char *ring = NULL;
        if (RequestVideoStreamBuffer(c->vdec, want, &buf, &bsize, &ring, &rsize, 0) != 0) return -1;
        if (bsize <= 0) return -1;
        int chunk = want < bsize ? want : bsize;
        memcpy(buf, data + off, chunk);
        VideoStreamDataInfo di;
        memset(&di, 0, sizeof(di));
        di.pData = buf; di.nLength = chunk; di.nPts = pts;
        di.bIsFirstPart = first;
        di.bIsLastPart = (off + chunk >= len) ? 1 : 0;
        di.nStreamIndex = 0; di.bValid = 1;
        if (SubmitVideoStreamData(c->vdec, &di, 0) != 0) return -1;
        off += chunk; first = 0;
    }
    return 0;
}

static void dec_pump(ShimCtx *c, int eos)
{
    int idle = 0;
    for (int guard = 0; guard < 256; guard++) {
        int dr = DecodeVideoStream(c->vdec, eos, 0, 0, 0);
        int got = 0;
        VideoPicture *pic;
        while ((pic = RequestPicture(c->vdec, 0)) != NULL) {
            dec_emit_frame(c, pic);
            ReturnPicture(c->vdec, pic);
            got = 1;
        }
        if (got) idle = 0;
        dbg("[shim] dec dr=%d got=%d\n", dr, got);
        if (dr == VDECODE_RESULT_FRAME_DECODED || dr == VDECODE_RESULT_KEYFRAME_DECODED) continue;
        if (dr == VDECODE_RESULT_NO_FRAME_BUFFER) continue;
        if (dr == VDECODE_RESULT_NO_BITSTREAM || dr == VDECODE_RESULT_CONTINUE || dr == VDECODE_RESULT_OK) {
            if (got) continue;
            if (++idle > 2) break;
            continue;
        }
        if (dr < 0) break;
    }
}

static void dec_prefix_append(ShimCtx *c, const uint8_t *data, int len)
{
    if (len <= 0) return;
    if (c->dec_prefix_len + len > c->dec_prefix_cap) {
        int cap = c->dec_prefix_cap ? c->dec_prefix_cap : 4096;
        while (cap < c->dec_prefix_len + len) cap *= 2;
        uint8_t *nb = realloc(c->dec_prefix, cap);
        if (!nb) return;
        c->dec_prefix = nb; c->dec_prefix_cap = cap;
    }
    memcpy(c->dec_prefix + c->dec_prefix_len, data, len);
    c->dec_prefix_len += len;
}

static int dec_split_aus(ShimCtx *c, const uint8_t *buf, int len, AuSpan *aus, int max_au)
{
    int h265 = (c->coding == MPP_VIDEO_CodingHEVC);
    int cap = 1024;
    int *noff = malloc(cap * sizeof(int)), *nlen = malloc(cap * sizeof(int));
    int *ntype = malloc(cap * sizeof(int)), *nfirst = malloc(cap * sizeof(int));
    int cnt = 0, n = 0;
    if (!noff || !nlen || !ntype || !nfirst) { free(noff); free(nlen); free(ntype); free(nfirst); return 0; }
    for (int i = 0; i + 3 < len; ) {
        int sc = 0;
        if (buf[i]==0 && buf[i+1]==0 && buf[i+2]==0 && buf[i+3]==1) sc = 4;
        else if (buf[i]==0 && buf[i+1]==0 && buf[i+2]==1) sc = 3;
        if (!sc) { i++; continue; }
        int ns = i + sc, j = ns;
        while (j + 3 <= len) {
            if ((j+4<=len && buf[j]==0&&buf[j+1]==0&&buf[j+2]==0&&buf[j+3]==1) ||
                (buf[j]==0&&buf[j+1]==0&&buf[j+2]==1)) break;
            j++;
        }
        if (j > len) j = len;
        if (cnt < cap && ns < len) {
            noff[cnt] = i; nlen[cnt] = j - i;
            if (h265) {
                ntype[cnt] = (buf[ns] >> 1) & 0x3f;
                nfirst[cnt] = (ntype[cnt] < 32 && ns + 2 < len) ? ((buf[ns+2] >> 7) & 1) : 0;
            } else {
                ntype[cnt] = buf[ns] & 0x1f;
                int bitpos = (ns + 1) * 8, v = 0, lz = 0;
                while (bitpos < len * 8 && ((buf[bitpos>>3] >> (7 - (bitpos & 7))) & 1) == 0) { lz++; bitpos++; }
                bitpos++;
                for (int k = 0; k < lz && bitpos < len * 8; k++, bitpos++)
                    v = (v << 1) | ((buf[bitpos>>3] >> (7 - (bitpos & 7))) & 1);
                v = ((1 << lz) - 1) + v;
                nfirst[cnt] = (ntype[cnt] == 1 || ntype[cnt] == 5) ? (v == 0) : 0;
            }
            cnt++;
        }
        i = j;
    }
    if (cnt == 0) {
        if (len > 0 && max_au > 0) { aus[0].off = 0; aus[0].len = len; aus[0].has_vcl = 1; n = 1; }
        free(noff); free(nlen); free(ntype); free(nfirst);
        return n;
    }
    int cur_start = -1, cur_vcl = 0;
    for (int k = 0; k < cnt && n < max_au; k++) {
        int is_vcl = h265 ? (ntype[k] < 32) : (ntype[k] == 1 || ntype[k] == 5);
        int new_pic = 0;
        if (cur_start < 0) new_pic = 1;
        else if (is_vcl && (nfirst[k] || !cur_vcl)) new_pic = 1;
        else if (!is_vcl && cur_vcl) new_pic = 1;
        if (new_pic) {
            if (cur_start >= 0) { aus[n].off = cur_start; aus[n].len = noff[k] - cur_start; aus[n].has_vcl = cur_vcl; n++; }
            cur_start = noff[k]; cur_vcl = 0;
        }
        if (is_vcl) cur_vcl = 1;
    }
    if (cur_start >= 0 && n < max_au) { aus[n].off = cur_start; aus[n].len = len - cur_start; aus[n].has_vcl = cur_vcl; n++; }
    free(noff); free(nlen); free(ntype); free(nfirst);
    return n;
}

static MPP_RET dec_put_packet(ShimCtx *c, MppPacket packet)
{
    ShimPacket *p = (ShimPacket *)packet;
    if (!c->dec_inited && dec_init(c) != 0) return MPP_ERR_UNKNOW;
    if (!p) return MPP_OK;
    if (p->eos) {
        dec_pump(c, 1);
        c->dec_pending_eos = 1;
        return MPP_OK;
    }
    if (!p->data || p->length == 0) return MPP_OK;
    AuSpan aus[64];
    int n = dec_split_aus(c, p->data, (int)p->length, aus, 64);
    dbg("[shim] dec put packet len=%zu -> %d au(s) pts=%lld\n", p->length, n, (long long)p->pts);
    for (int i = 0; i < n; i++) {
        if (!aus[i].has_vcl) {
            dec_prefix_append(c, p->data + aus[i].off, aus[i].len);
            continue;
        }
        if (c->dec_prefix_len > 0) {
            int plen = c->dec_prefix_len, alen = aus[i].len;
            uint8_t *comb = malloc(plen + alen);
            if (comb) {
                memcpy(comb, c->dec_prefix, plen);
                memcpy(comb + plen, p->data + aus[i].off, alen);
                dec_submit_au(c, comb, plen + alen, p->pts);
                free(comb);
            }
            c->dec_prefix_len = 0;
        } else {
            dec_submit_au(c, p->data + aus[i].off, aus[i].len, p->pts);
        }
        dec_pump(c, 0);
    }
    return MPP_OK;
}

static MPP_RET dec_get_frame(ShimCtx *c, MppFrame *frame)
{
    *frame = NULL;
    if (!c || !c->dec_inited) return MPP_OK;
    if (c->dec_qn > 0 && !c->dec_info_sent) {
        ShimFrame *head = c->dec_q[c->dec_qh];
        ShimFrame *f = calloc(1, sizeof(*f));
        if (!f) return MPP_ERR_NOMEM;
        f->magic = SHIM_MAGIC; f->refcnt = 1;
        f->width = head->width; f->height = head->height;
        f->hor_stride = head->hor_stride; f->ver_stride = head->ver_stride;
        f->fmt = MPP_FMT_YUV420SP;
        f->info_change = 1;
        f->meta = (MppMeta)meta_new();
        c->dec_info_sent = 1;
        *frame = (MppFrame)f;
        dbg("[shim] dec info_change %dx%d\n", f->width, f->height);
        return MPP_OK;
    }
    if (c->dec_qn > 0) {
        *frame = (MppFrame)c->dec_q[c->dec_qh];
        c->dec_qh = (c->dec_qh + 1) & 31;
        c->dec_qn--;
        dbg("[shim] dec pop frame qn=%d\n", c->dec_qn);
        return MPP_OK;
    }
    if (c->dec_pending_eos && !c->dec_eos_sent) {
        ShimFrame *f = calloc(1, sizeof(*f));
        if (!f) return MPP_ERR_NOMEM;
        f->magic = SHIM_MAGIC; f->refcnt = 1; f->eos = 1;
        f->meta = (MppMeta)meta_new();
        c->dec_eos_sent = 1;
        *frame = (MppFrame)f;
        dbg("[shim] dec emit eos frame\n");
        return MPP_OK;
    }
    return MPP_OK;
}

/* ------------------------------------------------------------------ */
/* MppApi impl                                                         */
/* ------------------------------------------------------------------ */
static MPP_RET api_reset(MppCtx ctx)
{
    ShimCtx *c = (ShimCtx *)ctx;
    if (!c) return MPP_OK;
    if (c->type == MPP_CTX_DEC) {
        dec_destroy(c);
        return MPP_OK;
    }
    if (c->venc) {
        enc_destroy(c);
        c->dirty = 1;
    }
    return MPP_OK;
}

static MPP_RET api_control(MppCtx ctx, MpiCmd cmd, MppParam param)
{
    ShimCtx *c = (ShimCtx *)ctx;
    if (!c) return MPP_ERR_VALUE;
    dbg("[shim] control cmd=0x%x param=%p\n", cmd, param);
    switch (cmd) {
    case MPP_ENC_GET_CFG:
        /* param is MppEncCfg created by mpp_enc_cfg_init; defaults already there */
        return MPP_OK;
    case MPP_ENC_SET_CFG: {
        ShimEncCfg *src = (ShimEncCfg *)param;
        if (!src) return MPP_ERR_VALUE;
        int w = src->width, h = src->height;
        c->cfg = *src;
        if (!c->inited || w != c->venc_w || h != c->venc_h ||
            src->hor_stride != c->venc_stride || src->ver_stride != c->venc_vstride)
            c->dirty = 1;
        c->cfg_valid = 1;
        return MPP_OK;
    }
    case MPP_ENC_SET_HEADER_MODE:
        if (param) c->header_mode = *(MppEncHeaderMode *)param;
        dbg("[shim] header_mode=%d\n", c->header_mode);
        return MPP_OK;
    case MPP_ENC_GET_HEADER_MODE:
        if (param) *(MppEncHeaderMode *)param = c->header_mode;
        return MPP_OK;
    case MPP_DEC_SET_EXT_BUF_GROUP:
        c->dec_group = (MppBufferGroup)param;
        dbg("[shim] dec ext buf group %p\n", param);
        return MPP_OK;
    case MPP_DEC_GET_STREAM_COUNT:
        if (param) *(RK_S32 *)param = 0;
        return MPP_OK;
    case MPP_DEC_SET_INFO_CHANGE_READY:
    case MPP_SET_OUTPUT_BLOCK:
    case MPP_SET_OUTPUT_BLOCK_TIMEOUT:
    case MPP_SET_INPUT_BLOCK:
    case MPP_SET_INPUT_TIMEOUT:
    case MPP_DEC_SET_OUTPUT_FORMAT:
        return MPP_OK;
    case MPP_ENC_GET_HDR_SYNC: {
        MppPacket pkt = (MppPacket)param;
        if (!c->inited || c->dirty) {
            if (enc_init(c) != 0) return MPP_ERR_UNKNOW;
        }
        ShimPacket *p = (ShimPacket *)pkt;
        if (!p || !p->data) return MPP_ERR_VALUE;
        size_t n = c->hdr_len < p->size ? c->hdr_len : p->size;
        memcpy(p->data, c->hdr_buf, n);
        p->pos = p->data;
        p->length = n;
        dbg("[shim] HDR_SYNC copy %zu bytes\n", n);
        return MPP_OK;
    }
    default:
        return MPP_OK;
    }
}

static MPP_RET api_encode_put_frame(MppCtx ctx, MppFrame frame)
{
    return enc_put_frame((ShimCtx *)ctx, frame);
}

static MPP_RET api_encode_get_packet(MppCtx ctx, MppPacket *packet)
{
    return enc_get_packet((ShimCtx *)ctx, packet);
}

static MPP_RET api_encode(MppCtx ctx, MppFrame frame, MppPacket *packet)
{
    MPP_RET r = api_encode_put_frame(ctx, frame);
    if (r != MPP_OK) return r;
    return api_encode_get_packet(ctx, packet);
}

static MPP_RET api_notsup(MppCtx ctx, MppPacket packet, MppFrame *frame)
{ (void)ctx; (void)packet; if (frame) *frame = NULL; return MPP_OK; }

static MPP_RET api_dec_put_packet(MppCtx ctx, MppPacket packet)
{
    ShimCtx *c = (ShimCtx *)ctx;
    if (!c) return MPP_ERR_VALUE;
    return dec_put_packet(c, packet);
}

static MPP_RET api_dec_get_frame(MppCtx ctx, MppFrame *frame)
{
    ShimCtx *c = (ShimCtx *)ctx;
    if (!c) { if (frame) *frame = NULL; return MPP_ERR_VALUE; }
    return dec_get_frame(c, frame);
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */
MPP_RET mpp_create(MppCtx *ctx, MppApi **mpi)
{
    ShimCtx *c = calloc(1, sizeof(*c));
    if (!c) return MPP_ERR_NOMEM;
    c->magic = SHIM_MAGIC;
    c->api.size = sizeof(MppApi);
    c->api.version = 0x20260101;
    c->api.decode = api_notsup;
    c->api.decode_put_packet = api_dec_put_packet;
    c->api.decode_get_frame = api_dec_get_frame;
    c->api.encode = api_encode;
    c->api.encode_put_frame = api_encode_put_frame;
    c->api.encode_get_packet = api_encode_get_packet;
    c->api.reset = api_reset;
    c->api.control = api_control;
    c->header_mode = MPP_ENC_HEADER_MODE_DEFAULT;
    *ctx = (MppCtx)c;
    if (mpi) *mpi = &c->api;
    quiet_cedar_logs();
    dbg("[shim] mpp_create -> ctx=%p\n", (void *)c);
    return MPP_OK;
}

MPP_RET mpp_init(MppCtx ctx, MppCtxType type, MppCodingType coding)
{
    ShimCtx *c = (ShimCtx *)ctx;
    if (!c) return MPP_ERR_VALUE;
    c->type = type;
    c->coding = coding;
    dbg("[shim] mpp_init type=%d coding=%d\n", type, coding);
    return MPP_OK;
}

MPP_RET mpp_destroy(MppCtx ctx)
{
    ShimCtx *c = (ShimCtx *)ctx;
    if (!c) return MPP_OK;
    enc_destroy(c);
    dec_destroy(c);
    free(c->hdr_buf);
    free(c->dec_prefix);
    free(c);
    return MPP_OK;
}

MPP_RET mpp_check_support_format(MppCtxType type, MppCodingType coding)
{
    dbg("[shim] check_support_format type=%d coding=%d\n", type, coding);
    if (type == MPP_CTX_ENC) {
        if (coding == MPP_VIDEO_CodingAVC || coding == MPP_VIDEO_CodingHEVC ||
            coding == MPP_VIDEO_CodingMJPEG)
            return MPP_OK;
        return MPP_ERR_VALUE;
    }
    if (coding == MPP_VIDEO_CodingAVC || coding == MPP_VIDEO_CodingHEVC ||
        coding == MPP_VIDEO_CodingMJPEG)
        return MPP_OK;
    return MPP_ERR_VALUE;
}

void mpp_show_support_format(void) { }
void mpp_show_color_format(void) { }
