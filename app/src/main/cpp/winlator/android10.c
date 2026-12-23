// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <linux/stat.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

// Bionic added statx in API 30. GIO requests the usual file metadata
// and checks stx_mask before using optional fields such as birth time.
int statx(int dir, const char *path, int flags, unsigned mask, struct statx *out) {
    if ((flags & AT_STATX_SYNC_TYPE) == AT_STATX_SYNC_TYPE || (mask & STATX__RESERVED)) {
        errno = EINVAL;
        return -1;
    }
    struct stat st;
    if (fstatat(dir, path, &st, flags & ~AT_STATX_SYNC_TYPE) != 0) return -1;
    *out = (struct statx){
        .stx_mask = STATX_BASIC_STATS,
        .stx_blksize = st.st_blksize,
        .stx_nlink = st.st_nlink,
        .stx_uid = st.st_uid,
        .stx_gid = st.st_gid,
        .stx_mode = st.st_mode,
        .stx_ino = st.st_ino,
        .stx_size = st.st_size,
        .stx_blocks = st.st_blocks,
        .stx_atime = {st.st_atim.tv_sec, st.st_atim.tv_nsec},
        .stx_ctime = {st.st_ctim.tv_sec, st.st_ctim.tv_nsec},
        .stx_mtime = {st.st_mtim.tv_sec, st.st_mtim.tv_nsec},
        .stx_dev_major = major(st.st_dev),
        .stx_dev_minor = minor(st.st_dev),
        .stx_rdev_major = major(st.st_rdev),
        .stx_rdev_minor = minor(st.st_rdev),
    };
    return 0;
}

// Let libffi and libxshmfence use their normal no-memfd paths.
int memfd_create(const char *name, unsigned flags) {
    errno = ENOSYS;
    return -1;
}
