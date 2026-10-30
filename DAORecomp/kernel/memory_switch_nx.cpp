/*
 * Copyright (c) 2026, Tom Clay <tomc@tctechstuff.com>
 *
 * Portions of this software are derived from the Xenia project:
 * Copyright (c) 2022, Ben Vanik and Xenia project contributors
 * https://xenia.jp
 *
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 *    list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * Adapted from rexglue-sdk-nx, src/core/guest_memory_switch.cpp.
 */
#ifdef __SWITCH__
#include "memory_switch_nx.h"

#include <malloc.h>
#include <string.h>
#include <switch.h>

namespace dao::kernel::sw::nx
{
    namespace
    {
        // Under hbloader the environment carries the process handle. Started without it
        // (Ryubing running a bare NRO) it is 0, and Ryubing refuses the current-process pseudo
        // handle for the memory svcs; its handle table does hold the process, at 0x8000 in the
        // runs we saw, so scan for a handle svcQueryProcessMemory accepts. Never
        // reached on hardware under hbloader.
        Handle FindProcessHandle()
        {
            Handle h = envGetOwnProcessHandle();
            if (h != INVALID_HANDLE)
                return h;
            // svcQueryProcessMemory resolves a process handle only (svcGetProcessId also
            // accepts the main thread's, 0x8000).
            for (Handle c = 1; c < 0x40000; c++)
            {
                MemoryInfo mi;
                u32 pi;
                if (R_SUCCEEDED(svcQueryProcessMemory(&mi, &pi, c, reinterpret_cast<u64>(&mi))))
                {
                    char text[40] = "dao-guest-memory: process handle 0x";
                    char* o = text + strlen(text);
                    for (int i = 28; i >= 0; i -= 4)
                        *o++ = "0123456789ABCDEF"[(c >> i) & 15];
                    svcOutputDebugString(text, size_t(o - text));
                    return c;
                }
            }
            return CUR_PROCESS_HANDLE;
        }

        Handle Proc()
        {
            static const Handle handle = FindProcessHandle();
            return handle;
        }
    }

    bool ReserveWindow(Reservation& out, size_t size)
    {
        virtmemLock();
        out.base = static_cast<uint8_t*>(virtmemFindAslr(size, 0x200000));
        if (out.base)
            out.handle = virtmemAddReservation(out.base, size);
        virtmemUnlock();
        if (!out.handle)
            out.base = nullptr;
        return out.base != nullptr;
    }

    void ReleaseWindow(Reservation& r)
    {
        if (r.handle)
        {
            virtmemLock();
            virtmemRemoveReservation(static_cast<VirtmemReservation*>(r.handle));
            virtmemUnlock();
        }
        r = Reservation{};
    }

    bool AllocBacking(CodeBacking& out, size_t length, bool align2M, uint32_t& lastResult)
    {
        const size_t align = align2M ? 0x200000 : 0x1000;
        void* heap = memalign(align, length);
        if (!heap)
        {
            lastResult = 0xFFFF0001;
            return false;
        }
        memset(heap, 0, length);

        virtmemLock();
        void* alias = virtmemFindCodeMemory(length, align);
        Result rc = alias ? svcMapProcessCodeMemory(Proc(), reinterpret_cast<u64>(alias),
                                reinterpret_cast<u64>(heap), length) : 0;
        virtmemUnlock();
        if (!alias)
        {
            free(heap);
            lastResult = 0xFFFF0002;
            return false;
        }
        if (R_FAILED(rc))
        {
            free(heap);
            lastResult = rc;
            return false;
        }
        // The alias starts without write access.
        rc = svcSetProcessMemoryPermission(Proc(), reinterpret_cast<u64>(alias), length, Perm_Rw);
        if (R_FAILED(rc))
        {
            svcUnmapProcessCodeMemory(Proc(), reinterpret_cast<u64>(alias), reinterpret_cast<u64>(heap), length);
            free(heap);
            lastResult = rc;
            return false;
        }
        out.heap = heap;
        out.alias = static_cast<uint8_t*>(alias);
        out.length = length;
        return true;
    }

    void FreeBacking(CodeBacking& b)
    {
        if (!b.alias)
            return;
        svcUnmapProcessCodeMemory(Proc(), reinterpret_cast<u64>(b.alias), reinterpret_cast<u64>(b.heap), b.length);
        free(b.heap);
        b = CodeBacking{};
    }

    bool MapView(void* dst, void* src, size_t length, uint32_t& lastResult)
    {
        const Result rc = svcMapProcessMemory(dst, Proc(), reinterpret_cast<u64>(src), length);
        if (R_FAILED(rc))
        {
            lastResult = rc;
            return false;
        }
        return true;
    }

    bool UnmapView(void* dst, void* src, size_t length)
    {
        return R_SUCCEEDED(svcUnmapProcessMemory(dst, Proc(), reinterpret_cast<u64>(src), length));
    }
}
#endif
