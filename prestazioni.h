// Misure leggere di CPU, RAM, GPU e disco per il dock.
// Task Manager usa WMI/ETW per l'elenco dei processi; qui basta il quadro d'insieme, quindi si leggono
// GetSystemTimes/GlobalMemoryStatusEx, i contatori PDH di Windows e QueryVideoMemoryInfo di DXGI.
// Tutto il lavoro avviene su un thread a parte, una volta al secondo: il thread UI prende solo l'ultima copia.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "gpu.h"

namespace prestazioni {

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
inline double leggiGpu(PDH_HCOUNTER counter, std::size_t bytes) {
    if (!counter || !bytes) return 0;
    DWORD misura = (DWORD)bytes;
    DWORD quante = 0;
    std::vector<BYTE> buffer(bytes);
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &misura, &quante,
                                     reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data())) != ERROR_SUCCESS ||
        misura > buffer.size()) return 0;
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
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
    }

    Valori copia() const {
        std::lock_guard<std::mutex> g(mutex_);
        return ultimo_;
    }

private:
    void ciclo() {
        PDH_HQUERY query = nullptr;
        PDH_HCOUNTER gpu = nullptr, performanceCpu = nullptr, lettura = nullptr, scrittura = nullptr;
        if (PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS) {
            PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &gpu);
            PdhAddEnglishCounterW(query, L"\\Processor Information(_Total)\\% Processor Performance", 0, &performanceCpu);
            PdhAddEnglishCounterW(query, L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec", 0, &lettura);
            PdhAddEnglishCounterW(query, L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec", 0, &scrittura);
            PdhCollectQueryData(query);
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

            if (query) {
                PdhCollectQueryData(query);
                v.gpu = dettagli::leggiGpu(gpu, 32 * 1024);
                if (!v.gpu && gpu) {   // buffer piu' grande: il numero di istanze GPU cambia con i processi aperti
                    DWORD misura = 0, quante = 0;
                    if (PdhGetFormattedCounterArrayW(gpu, PDH_FMT_DOUBLE, &misura, &quante, nullptr) == static_cast<PDH_STATUS>(PDH_MORE_DATA) && misura)
                        v.gpu = dettagli::leggiGpu(gpu, misura);
                }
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
