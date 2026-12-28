/*
 * POSIX functions that devkitPro's newlib declares but nothing in libnx defines; the runtime
 * (kernel/host_file.h) and Xenia's FFmpeg call them. newlib's own headers are included so a
 * signature mismatch fails to compile instead of linking wrongly.
 *
 * pread/pwrite, posix_memalign and _getentropy_r are from rexglue-sdk-nx
 * (src/core/switch_libc_supplement.c, src/ui/switch_dk_libc.cpp), BSD-3-Clause:
 *
 *   Copyright (c) 2026, Tom Clay <tomc@tctechstuff.com>
 *
 *   Portions of this software are derived from the Xenia project:
 *   Copyright (c) 2022, Ben Vanik and Xenia project contributors
 *   https://xenia.jp
 *
 *   All rights reserved.
 *
 *   Redistribution and use in source and binary forms, with or without
 *   modification, are permitted provided that the following conditions are met:
 *
 *   1. Redistributions of source code must retain the above copyright notice, this
 *      list of conditions and the following disclaimer.
 *
 *   2. Redistributions in binary form must reproduce the above copyright notice,
 *      this list of conditions and the following disclaimer in the documentation
 *      and/or other materials provided with the distribution.
 *
 *   3. Neither the name of the copyright holder nor the names of its
 *      contributors may be used to endorse or promote products derived from
 *      this software without specific prior written permission.
 *
 *   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 *   AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 *   IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 *   DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 *   FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 *   DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 *   SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 *   CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 *   OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 *   OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * sysconf and iconv are this repo's.
 */
#include <errno.h>
#include <fcntl.h>
#include <iconv.h>
#include <malloc.h>
#include <sys/reent.h>
#include <sys/types.h>
#include <unistd.h>

#include <switch.h>

/* pread/pwrite: lseek + read/write, which isn't atomic, so each descriptor has a lock (spread
 * over 64 stripes, so two files don't wait for each other) and the position is restored, as
 * pread guarantees. Only protects against other pread/pwrite calls on the same descriptor. */
#define DAO_STRIPES 64
static Mutex g_stripes[DAO_STRIPES]; /* zeroed = unlocked */

static Mutex* Stripe(int fd)
{
    return &g_stripes[(unsigned)fd % DAO_STRIPES];
}

ssize_t pread(int fd, void* buf, size_t nbytes, off_t offset)
{
    if (offset < 0)
    {
        errno = EINVAL;
        return -1;
    }
    Mutex* m = Stripe(fd);
    mutexLock(m);
    ssize_t r = -1;
    const off_t before = lseek(fd, 0, SEEK_CUR);
    if (before >= 0 && lseek(fd, offset, SEEK_SET) == offset)
    {
        r = read(fd, buf, nbytes);
        const int e = errno;
        lseek(fd, before, SEEK_SET);
        errno = e;
    }
    mutexUnlock(m);
    return r;
}

ssize_t pwrite(int fd, const void* buf, size_t nbytes, off_t offset)
{
    if (offset < 0)
    {
        errno = EINVAL;
        return -1;
    }
    Mutex* m = Stripe(fd);
    mutexLock(m);
    ssize_t r = -1;
    const off_t before = lseek(fd, 0, SEEK_CUR);
    if (before >= 0 && lseek(fd, offset, SEEK_SET) == offset)
    {
        r = write(fd, buf, nbytes);
        const int e = errno;
        lseek(fd, before, SEEK_SET);
        errno = e;
    }
    mutexUnlock(m);
    return r;
}

/* FFmpeg's av_malloc. Blocks from newlib's memalign are released with free(), as POSIX requires
 * of posix_memalign's. */
int posix_memalign(void** result, size_t alignment, size_t bytes)
{
    if (alignment < sizeof(void*) || (alignment & (alignment - 1)) != 0)
        return EINVAL;
    void* block = memalign(alignment, bytes);
    if (!block && bytes)
        return ENOMEM;
    *result = block;
    return 0;
}

/* newlib's getentropy forwards to this platform hook, which libnx doesn't provide (std::random_device,
 * FFmpeg). randomGet is a ChaCha generator seeded from the kernel's entropy. Requests cap at 256 bytes. */
int _getentropy_r(struct _reent* r, void* buf, size_t len)
{
    if (len > 256)
    {
        r->_errno = EIO;
        return -1;
    }
    randomGet(buf, len);
    return 0;
}

/* FFmpeg's av_cpu_count and page-size queries. Applications get three of the four cores. */
long sysconf(int name)
{
    switch (name)
    {
    case _SC_NPROCESSORS_ONLN:
    case _SC_NPROCESSORS_CONF:
        return 3;
    case _SC_PAGESIZE:
        return 0x1000;
    default:
        errno = EINVAL;
        return -1;
    }
}

/* FFmpeg converts subtitle character sets with iconv (never, for XMA): no converters. */
iconv_t iconv_open(const char* to, const char* from)
{
    (void)to;
    (void)from;
    errno = EINVAL;
    return (iconv_t)-1;
}

size_t iconv(iconv_t cd, char** in, size_t* inLeft, char** out, size_t* outLeft)
{
    (void)cd; (void)in; (void)inLeft; (void)out; (void)outLeft;
    errno = EBADF;
    return (size_t)-1;
}

int iconv_close(iconv_t cd)
{
    (void)cd;
    return 0;
}
