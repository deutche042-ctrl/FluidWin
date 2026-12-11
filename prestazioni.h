// Lettore leggero delle prestazioni di sistema (CPU, RAM, disco, rete) per il monitor nel dock.
// Campionamento in un thread a parte, lettura lock-free lato UI (copia sotto SRWLOCK).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <cstdint>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <string>

namespace prestazioni {

struct Dati {
    float cpu = 0.0f;            // 0..100
    float ram = 0.0f;            // 0..100
    uint64_t ramUsata = 0;       // byte
    uint64_t ramTotale = 0;      // byte
    uint64_t discoUsato = 0;     // byte (volume di sistema)
    uint64_t discoTotale = 0;    // byte
    uint64_t netRxSec = 0;       // byte/s (tutte le interfacce)
    uint64_t netTxSec = 0;       // byte/s
    uint64_t uptimeMs = 0;
    UINT versione = 0;
};

class Monitor {
public:
    static Monitor& io() { static Monitor m; return m; }

    void avvia(HWND hwnd, UINT msg) {
        if (thread) return;
        hwnd_ = hwnd;
        msg_ = msg;
        stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stopEvent) return;
        thread = CreateThread(nullptr, 0, threadProc, this, 0, nullptr);
        if (!thread) { CloseHandle(stopEvent); stopEvent = nullptr; }
    }

    void ferma(DWORD ms = 2000) {
        if (!thread) {
            if (stopEvent) { CloseHandle(stopEvent); stopEvent = nullptr; }
            return;
        }
        SetEvent(stopEvent);
        const DWORD w = WaitForSingleObject(thread, ms);
        if (w == WAIT_OBJECT_0) {
            CloseHandle(thread); thread = nullptr;
            CloseHandle(stopEvent); stopEvent = nullptr;
        }
        // se non esce in tempo, lasciamo che il processo muoia col thread (non tocchiamo l'handle)
    }

    Dati copia() {
        AcquireSRWLockShared(&lock);
        Dati d = dati;
        ReleaseSRWLockShared(&lock);
        return d;
    }

private:
    SRWLOCK lock = SRWLOCK_INIT;
    Dati dati;
    HANDLE thread = nullptr;
    HANDLE stopEvent = nullptr;
    HWND hwnd_ = nullptr;
    UINT msg_ = 0;

    static uint64_t ft64(const FILETIME& ft) {
        return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    }

    static DWORD WINAPI threadProc(LPVOID p) {
        auto* self = (Monitor*)p;
        self->loop();
        return 0;
    }

    void loop() {
        // CPU baseline
        FILETIME idle0{}, kernel0{}, user0{};
        GetSystemTimes(&idle0, &kernel0, &user0);
        uint64_t prevIdle = ft64(idle0), prevKernel = ft64(kernel0), prevUser = ft64(user0);

        // Rete baseline (GetIfTable2: Vista+, disponibile su Win10; linkata da iphlpapi)
        uint64_t prevRx = 0, prevTx = 0;
        bool netOk = false;
        prevNet(prevRx, prevTx, netOk);

        ULONGLONG prevTick = GetTickCount64();
        bool primo = true;

        for (;;) {
            const DWORD attesa = primo ? 200 : 1000;
            primo = false;
            if (WaitForSingleObject(stopEvent, attesa) == WAIT_OBJECT_0) break;

            Dati n;
            // CPU
            FILETIME idle1{}, kernel1{}, user1{};
            if (GetSystemTimes(&idle1, &kernel1, &user1)) {
                const uint64_t idle = ft64(idle1), kernel = ft64(kernel1), user = ft64(user1);
                const uint64_t idleD = idle - prevIdle;
                const uint64_t kernelD = kernel - prevKernel;
                const uint64_t userD = user - prevUser;
                const uint64_t total = kernelD + userD;
                if (total > 0) {
                    const double uso = 1.0 - (double)idleD / (double)total;
                    n.cpu = (float)std::clamp(uso * 100.0, 0.0, 100.0);
                }
                prevIdle = idle; prevKernel = kernel; prevUser = user;
            }

            // RAM
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
            if (GlobalMemoryStatusEx(&ms)) {
                n.ram = (float)std::clamp((double)ms.dwMemoryLoad, 0.0, 100.0);
                n.ramTotale = ms.ullTotalPhys;
                n.ramUsata = (ms.ullTotalPhys > ms.ullAvailPhys) ? (ms.ullTotalPhys - ms.ullAvailPhys) : 0;
            }

            // Disco (volume di sistema)
            wchar_t winDir[MAX_PATH] = L"";
            UINT len = GetWindowsDirectoryW(winDir, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                wchar_t root[4] = { winDir[0], L':', L'\\', 0 };
                ULARGE_INTEGER freeBytes{}, totalBytes{}, totalFree{};
                if (GetDiskFreeSpaceExW(root, &freeBytes, &totalBytes, &totalFree)) {
                    n.discoTotale = totalBytes.QuadPart;
                    n.discoUsato = (totalBytes.QuadPart > freeBytes.QuadPart) ? (totalBytes.QuadPart - freeBytes.QuadPart) : 0;
                }
            }

            // Rete
            const ULONGLONG now = GetTickCount64();
            const double dt = (prevTick > 0 && now > prevTick) ? ((double)(now - prevTick) / 1000.0) : 1.0;
            prevTick = now;
            uint64_t rx = 0, tx = 0; bool ok = false;
            prevNet(rx, tx, ok);
            if (ok && netOk && dt > 0.0) {
                if (rx >= prevRx) n.netRxSec = (uint64_t)((double)(rx - prevRx) / dt);
                if (tx >= prevTx) n.netTxSec = (uint64_t)((double)(tx - prevTx) / dt);
            }
            if (ok) { prevRx = rx; prevTx = tx; netOk = true; }

            n.uptimeMs = GetTickCount64();

            bool cambiato = false;
            AcquireSRWLockExclusive(&lock);
            n.versione = dati.versione + 1;
            // evita notifica se nulla e' cambiato in modo visibile
            cambiato = (n.versione == 1) ||
                       ((int)std::lround(n.cpu) != (int)std::lround(dati.cpu)) ||
                       ((int)std::lround(n.ram) != (int)std::lround(dati.ram)) ||
                       (n.ramUsata / (1024ull * 1024ull * 64ull) != dati.ramUsata / (1024ull * 1024ull * 64ull)) ||
                       (n.netRxSec / 10240ull != dati.netRxSec / 10240ull) ||
                       (n.netTxSec / 10240ull != dati.netTxSec / 10240ull);
            dati = n;
            ReleaseSRWLockExclusive(&lock);

            if (cambiato && hwnd_ && msg_) PostMessageW(hwnd_, msg_, 0, 0);
        }
    }

    static void prevNet(uint64_t& rx, uint64_t& tx, bool& ok) {
        rx = 0; tx = 0; ok = false;
        MIB_IF_TABLE2* table = nullptr;
        if (GetIfTable2(&table) != NO_ERROR || !table) return;
        for (ULONG i = 0; i < table->NumEntries; i++) {
            const MIB_IF_ROW2& r = table->Table[i];
            if (r.Type == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if (r.OperStatus != IfOperStatusUp) continue;
            rx += r.InOctets;
            tx += r.OutOctets;
        }
        FreeMibTable(table);
        ok = true;
    }
};

// Formatta byte in modo leggibile (KB/MB/GB/TB).
inline std::wstring fmtByte(uint64_t b) {
    const wchar_t* u = L"B";
    double v = (double)b;
    if (v >= 1024.0) { v /= 1024.0; u = L"KB"; }
    if (v >= 1024.0) { v /= 1024.0; u = L"MB"; }
    if (v >= 1024.0) { v /= 1024.0; u = L"GB"; }
    if (v >= 1024.0) { v /= 1024.0; u = L"TB"; }
    wchar_t buf[64];
    if (v >= 100.0 || (wcscmp(u, L"B") == 0))
        swprintf(buf, 64, L"%.0f %s", v, u);
    else if (v >= 10.0)
        swprintf(buf, 64, L"%.1f %s", v, u);
    else
        swprintf(buf, 64, L"%.2f %s", v, u);
    return buf;
}

inline std::wstring fmtByteSec(uint64_t b) {
    return fmtByte(b) + L"/s";
}

inline std::wstring fmtDurata(uint64_t ms) {
    uint64_t s = ms / 1000;
    const uint64_t d = s / 86400; s %= 86400;
    const uint64_t h = s / 3600; s %= 3600;
    const uint64_t m = s / 60;
    wchar_t buf[64];
    if (d > 0) swprintf(buf, 64, L"%llud %lluh", (unsigned long long)d, (unsigned long long)h);
    else if (h > 0) swprintf(buf, 64, L"%lluh %llum", (unsigned long long)h, (unsigned long long)m);
    else swprintf(buf, 64, L"%llum", (unsigned long long)m);
    return buf;
}

} // namespace prestazioni
