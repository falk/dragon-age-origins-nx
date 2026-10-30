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
        Handle s_received = INVALID_HANDLE;

        // Server side: takes the one request and keeps the handle it carries.
        void ReceiveHandle(void* arg)
        {
            Handle server = Handle(reinterpret_cast<uintptr_t>(arg));
            void* tls = armGetTls();
            hipcMakeRequestInline(tls);   // empty receive buffer
            s32 index = 0;
            if (R_SUCCEEDED(svcReplyAndReceive(&index, &server, 1, INVALID_HANDLE, UINT64_MAX)))
            {
                const HipcParsedRequest request = hipcParseRequest(tls);
                if (request.meta.num_copy_handles == 1)
                    s_received = request.data.copy_handles[0];
            }
            svcCloseHandle(server);
        }

        // Under hbloader the environment carries the process handle. Started without it
        // (Ryubing running a bare NRO) it is 0, and the memory svcs refuse the pseudo
        // handle. A real one comes from sending the pseudo handle to ourselves: the kernel
        // turns a copied CUR_PROCESS_HANDLE into a handle of the process on the receiving
        // side (the way hbloader gets its own).
        Handle FindProcessHandle()
        {
            Handle h = envGetOwnProcessHandle();
            if (h != INVALID_HANDLE)
                return h;
            Handle server, client;
            if (R_FAILED(svcCreateSession(&server, &client, false, 0)))
                return CUR_PROCESS_HANDLE;
            Thread thread;
            if (R_FAILED(threadCreate(&thread, ReceiveHandle, reinterpret_cast<void*>(uintptr_t(server)), nullptr,
                    0x4000, 0x2B, -2)))
            {
                svcCloseHandle(server);
                svcCloseHandle(client);
                return CUR_PROCESS_HANDLE;
            }
            threadStart(&thread);
            hipcMakeRequestInline(armGetTls(), .num_copy_handles = 1).copy_handles[0] = CUR_PROCESS_HANDLE;
            svcSendSyncRequest(client);   // fails once the server closes without a reply
            svcCloseHandle(client);
            threadWaitForExit(&thread);
            threadClose(&thread);
            if (s_received == INVALID_HANDLE)
                return CUR_PROCESS_HANDLE;
            const char text[] = "dao-guest-memory: process handle from a session to ourselves";
            svcOutputDebugString(text, sizeof(text) - 1);
            return s_received;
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
        const Handle proc = Proc();   // first call may start a thread: not under virtmemLock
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
        Result rc = alias ? svcMapProcessCodeMemory(proc, reinterpret_cast<u64>(alias),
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
