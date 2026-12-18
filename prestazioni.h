// Lettori leggeri delle prestazioni di sistema per il dock: due campionatori indipendenti, stesso namespace.
//
//  - Monitor + Dati: quadro d'insieme per la pagina delle prestazioni e il widget (CPU, RAM, disco di sistema, rete,
//    uptime). Un thread, SRWLOCK, lettura lock-free lato UI. Formattatori fmtByte/fmtByteSec/fmtDurata.
//  - Campionatore + Valori: capsula nel dock (CPU, RAM, GPU via PDH + DXGI, disco come velocita'). Un thread suo.
//
// Erano due file distinti arrivati con due PR diverse (#19 e la 1.5.3) e si contendevano lo stesso nome: qui stanno
// insieme, ognuno con la sua API, cosi' chi legge le due cose non deve scegliere. Unificarli in un thread solo e' il
// passo successivo (adesso ci sono due PdhOpenQuery per processo).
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
#include <pdh.h>
#include <pdhmsg.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "gpu.h"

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

    bool ferma(DWORD ms = 2000) {
        if (!thread) {
            if (stopEvent) { CloseHandle(stopEvent); stopEvent = nullptr; }
            return true;
        }
        SetEvent(stopEvent);
        const DWORD w = WaitForSingleObject(thread, ms);
        const bool ok = (w == WAIT_OBJECT_0);
        if (ok) {
            CloseHandle(thread); thread = nullptr;
            CloseHandle(stopEvent); stopEvent = nullptr;
        }
        return ok;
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
        swprintf(buf, 64, L"%.0f %ls", v, u);
    else if (v >= 10.0)
        swprintf(buf, 64, L"%.1f %ls", v, u);
    else
        swprintf(buf, 64, L"%.2f %ls", v, u);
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

// ---------------------------------------------------------------------------
// capsula del dock (1.5.3)

struct Valori {
    double cpu = 0;                 // percentuale 0..100
    double cpuGHz = 0;              // frequenza stimata dal contatore "% Processor Performance"
    double ram = 0;                 // percentuale 0..100
    double gpu = 0;                 // percentuale 0..100
    double discoLettura = 0;        // byte al secondo
    double discoScrittura = 0;      // byte al secondo
    unsigned long long ramUsata = 0;
    unsigned long long ramTotale = 0;
    unsigned long long vramUsata = 0;
    unsigned long long vramBudget = 0;
    std::wstring gpuNome;
    std::uint64_t versione = 0;
};

namespace dettagli {

inline double percentoFiletime(const FILETIME& a) {
    ULARGE_INTEGER v{};
    v.LowPart = a.dwLowDateTime;
    v.HighPart = a.dwHighDateTime;
    return (double)v.QuadPart;
}

// Tutte le istanze di "\GPU Engine(*)\Utilization Percentage" sono per processo e per motore.
// Si sommano per tipo di motore (3D, Copy, VideoDecode...) e si prende il motore piu' occupato:
// e' il numero che interessa a colpo d'occhio, senza contare piu' volte lo stesso lavoro.
inline double leggiGpu(PDH_HCOUNTER counter) {
    if (!counter) return 0;
    DWORD misura = 0, quante = 0;
    // (prima la misura giusta: il numero di istanze GPU cambia con i processi aperti, e una lettura riuscita a 0%
    // non deve far rifare la query grande a ogni giro)
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &misura, &quante, nullptr) !=
        static_cast<PDH_STATUS>(PDH_MORE_DATA) || !misura) return 0;
    std::vector<BYTE> buffer(misura);
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &misura, &quante,
                                     reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data())) != ERROR_SUCCESS) return 0;
    std::unordered_map<std::wstring, double> perMotore;
    const auto* voci = reinterpret_cast<const PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
    for (DWORD i = 0; i < quante; i++) {
        if (!voci[i].szName ||
            (voci[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && voci[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA)) continue;
        std::wstring nome = voci[i].szName;
        std::wstring tipo = L"totale";
        const size_t p = nome.find(L"engtype_");
        if (p != std::wstring::npos) tipo = nome.substr(p);
        perMotore[tipo] += voci[i].FmtValue.doubleValue;
    }
    double massimo = 0;
    for (const auto& x : perMotore) massimo = std::max(massimo, x.second);
    return std::clamp(massimo, 0.0, 100.0);
}

inline double valoreSemplice(PDH_HCOUNTER counter) {
    if (!counter) return 0;
    PDH_FMT_COUNTERVALUE v{};
    if (PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE, nullptr, &v) != ERROR_SUCCESS ||
        (v.CStatus != PDH_CSTATUS_VALID_DATA && v.CStatus != PDH_CSTATUS_NEW_DATA)) return 0;
    return std::max(0.0, v.doubleValue);
}

}  // namespace dettagli

// Campionatore: avvia/ferma il thread; copia() e' l'unico accesso dal thread UI.
class Campionatore {
public:
    Campionatore() = default;
    ~Campionatore() { ferma(); }
    Campionatore(const Campionatore&) = delete;
    Campionatore& operator=(const Campionatore&) = delete;

    bool avvia() {
        if (thread_.joinable()) return true;
        fermo_ = false;
        try { thread_ = std::thread(&Campionatore::ciclo, this); }
        catch (...) { return false; }
        return true;
    }

    void ferma() {
        fermo_ = true;
        // (dopo il join il thread resta joinable: lasciarlo cosi' e' `std::terminate` nel distruttore)
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
            thread_.join();
            thread_ = std::thread();
        }
    }

    Valori copia() const {
        std::lock_guard<std::mutex> g(mutex_);
        return ultimo_;
    }

private:
    void ciclo() {
        PDH_HQUERY query = nullptr;
        PDH_HCOUNTER gpu = nullptr, performanceCpu = nullptr, lettura = nullptr, scrittura = nullptr;
        bool queryOk = PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS;
        if (queryOk) {
            if (PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &gpu) != ERROR_SUCCESS) gpu = nullptr;
            if (PdhAddEnglishCounterW(query, L"\\Processor Information(_Total)\\% Processor Performance", 0, &performanceCpu) != ERROR_SUCCESS) performanceCpu = nullptr;
            if (PdhAddEnglishCounterW(query, L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec", 0, &lettura) != ERROR_SUCCESS) lettura = nullptr;
            if (PdhAddEnglishCounterW(query, L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec", 0, &scrittura) != ERROR_SUCCESS) scrittura = nullptr;
            queryOk = PdhCollectQueryData(query) == ERROR_SUCCESS;   // (prima raccolta: serve per avere un valore al giro dopo)
            if (!queryOk) { PdhCloseQuery(query); query = nullptr; }
        }

        DWORD cpuMHz = 0;
        DWORD bytes = sizeof(cpuMHz);
        RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"~MHz",
                     RRF_RT_REG_DWORD, nullptr, &cpuMHz, &bytes);

        IDXGIAdapter3* adapter = nullptr;
        {
            IDXGIDevice* dxgi = nullptr;
            IDXGIAdapter* base = nullptr;
            if (gpu::condivisa().dev &&
                SUCCEEDED(gpu::condivisa().dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi)) && dxgi &&
                SUCCEEDED(dxgi->GetAdapter(&base)) && base) {
                base->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&adapter);
                DXGI_ADAPTER_DESC1 desc{};
                if (adapter && SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                    std::lock_guard<std::mutex> g(mutex_);
                    ultimo_.gpuNome = desc.Description;
                }
            }
            if (base) base->Release();
            if (dxgi) dxgi->Release();
        }

        FILETIME cpuIdlePrima{}, cpuKernelPrima{}, cpuUserPrima{};
        bool cpuPrima = false;
        std::uint64_t versione = 0;
        while (!fermo_) {
            Valori v;
            {
                std::lock_guard<std::mutex> g(mutex_);
                v.gpuNome = ultimo_.gpuNome;
            }

            FILETIME idle{}, kernel{}, user{};
            if (GetSystemTimes(&idle, &kernel, &user)) {
                const double i = dettagli::percentoFiletime(idle);
                const double k = dettagli::percentoFiletime(kernel);
                const double u = dettagli::percentoFiletime(user);
                if (cpuPrima) {
                    const double di = i - dettagli::percentoFiletime(cpuIdlePrima);
                    const double dtot = (k - dettagli::percentoFiletime(cpuKernelPrima)) +
                                        (u - dettagli::percentoFiletime(cpuUserPrima));
                    if (dtot > 0) v.cpu = std::clamp((dtot - di) * 100.0 / dtot, 0.0, 100.0);
                }
                cpuIdlePrima = idle; cpuKernelPrima = kernel; cpuUserPrima = user; cpuPrima = true;
            }

            MEMORYSTATUSEX mem{};
            mem.dwLength = sizeof(mem);
            if (GlobalMemoryStatusEx(&mem)) {
                v.ram = (double)mem.dwMemoryLoad;
                v.ramTotale = mem.ullTotalPhys;
                v.ramUsata = mem.ullTotalPhys - mem.ullAvailPhys;
            }

            if (query && PdhCollectQueryData(query) == ERROR_SUCCESS) {
                v.gpu = dettagli::leggiGpu(gpu);
                const double perf = dettagli::valoreSemplice(performanceCpu);
                if (cpuMHz && perf > 0) v.cpuGHz = (double)cpuMHz * perf / 100000.0;
                v.discoLettura = dettagli::valoreSemplice(lettura);
                v.discoScrittura = dettagli::valoreSemplice(scrittura);
            }

            if (adapter) {
                DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                    v.vramUsata = info.CurrentUsage;
                    v.vramBudget = info.Budget;
                }
            }

            v.versione = ++versione;
            {
                std::lock_guard<std::mutex> g(mutex_);
                ultimo_ = std::move(v);
            }
            for (int i = 0; i < 10 && !fermo_; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        if (adapter) adapter->Release();
        if (query) PdhCloseQuery(query);
    }

    mutable std::mutex mutex_;
    Valori ultimo_{};
    std::thread thread_;
    std::atomic<bool> fermo_{false};
};
}  // namespace prestazioni
