// Musica in riproduzione, letta con l'API ufficiale dei controlli multimediali di Windows
// (Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager): e' la stessa che usa il riquadro
// multimediale di Windows sopra il volume, quindi funziona con Spotify, i browser, Lettore multimediale ecc.
// MinGW non ha le intestazioni di questa API: come in notifiche.h gli IID li si chiede all'oggetto (GetIids) e i
// metodi si chiamano per posizione, nell'ordine dei metadati ufficiali (Windows.Media.winmd). Ogni oggetto avuto
// si controlla col nome della sua classe prima di usarlo: se un aggiornamento di Windows cambiasse qualcosa, la
// musica semplicemente non compare (niente chiamate a caso).
// Tutto gira in un thread a parte (le chiamate aspettano Windows); il thread principale legge solo una copia.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <roapi.h>
#include <winstring.h>
#include <inspectable.h>
#include <shcore.h>
#include <wincodec.h>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <deque>
#include <atomic>
#include <algorithm>

namespace musica {

struct Brano {
    bool c = false;          // c'e' una sessione multimediale
    bool suona = false;      // in riproduzione (non in pausa)
    bool presente = false;   // la sorgente esiste ancora (sessione o processo vivo) anche in pausa
    DWORD pid = 0;           // processo che suona (0 se sconosciuto)
    std::wstring exe;        // eseguibile della sorgente (per non fidarsi di un pid riusato)
    std::wstring titolo, artista, aumid;
    std::vector<UINT> copertina;   // pixel BGRA premoltiplicati, LATO x LATO (vuoto se non c'e')
    UINT versione = 0;             // cambia quando cambiano titolo o copertina
};

constexpr int LATO = 96;   // misura della copertina tenuta in memoria

namespace abi {
template <class F> inline F metodo(void* o, int i) { return (F)(*(void***)o)[i]; }
inline void rilascia(void* o) { if (o) ((IUnknown*)o)->Release(); }
typedef HRESULT (STDMETHODCALLTYPE *FnPtr)(void*, void**);
typedef HRESULT (STDMETHODCALLTYPE *FnStr)(void*, HSTRING*);

inline std::wstring testo(HSTRING s) {
    UINT32 n = 0; const wchar_t* p = WindowsGetStringRawBuffer(s, &n);
    std::wstring r(p ? p : L"", p ? n : 0);
    WindowsDeleteString(s);
    return r;
}

// nome della classe WinRT dell'oggetto (per controllare di avere quello giusto)
inline bool classe(void* o, const wchar_t* nome) {
    if (!o) return false;
    HSTRING s = nullptr;
    if (FAILED(((IInspectable*)o)->GetRuntimeClassName(&s))) return false;
    const bool ok = testo(s) == nome;
    return ok;
}

// aspetta un'operazione asincrona (al massimo 'ms'): true se finita bene
inline bool attendi(void* op, int ms) {
    if (!op) return false;
    static const IID IID_Async = {0x00000036, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};   // IAsyncInfo
    void* info = nullptr; ((IUnknown*)op)->QueryInterface(IID_Async, &info);
    int stato = 0;
    for (int i = 0; i < ms && info; i++) {
        metodo<HRESULT (STDMETHODCALLTYPE*)(void*, int*)>(info, 7)(info, &stato);   // get_Status
        if (stato != 0) break;
        Sleep(1);
    }
    rilascia(info);
    return stato == 1;
}

// aspetta un'operazione asincrona che da' un oggetto e lo prende (GetResults); l'operazione si rilascia
inline void* risultato(void* op, int ms = 1500) {
    void* r = nullptr;
    if (attendi(op, ms)) metodo<FnPtr>(op, 8)(op, &r);
    rilascia(op);
    return r;
}
}  // namespace abi

// ---- riserva per chi non parla con GSMTC (MPC-HC, VLC, foobar2000, ...) ----
// L'app che suona si trova dall'audio di Windows (WASAPI): la sessione attiva il cui processo ha una finestra con un
// titolo. Il titolo della finestra fa da titolo del brano (MPC-HC ci mette il nome del file), la descrizione
// dell'eseguibile da artista.
inline std::wstring titoloFinestra(DWORD pid) {
    struct Cerca { DWORD pid; std::wstring titolo; } c{pid, L""};
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        Cerca* c = reinterpret_cast<Cerca*>(l);
        DWORD p = 0; GetWindowThreadProcessId(h, &p);
        if (p != c->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER) != nullptr) return TRUE;
        const int n = GetWindowTextLengthW(h);
        if (n <= 0) return TRUE;
        std::wstring t((size_t)n + 1, L'\0');
        const int m = GetWindowTextW(h, &t[0], n + 1);
        if (m <= 0) return TRUE;
        t.resize((size_t)m);
        if (t == L"Default IME" || t == L"MSCTFIME UI" || t == L"Program Manager") return TRUE;
        c->titolo = std::move(t);
        return FALSE;   // la prima finestra vera con un titolo
    }, reinterpret_cast<LPARAM>(&c));
    return c.titolo;
}

inline std::wstring descrizioneExe(const std::wstring& exe) {
    DWORD z = 0, n = GetFileVersionInfoSizeW(exe.c_str(), &z);
    if (!n || n > 4u * 1024 * 1024) return L"";
    std::vector<BYTE> buf(n);
    if (!GetFileVersionInfoW(exe.c_str(), 0, n, buf.data())) return L"";
    struct Lingua { WORD l, c; }* lg = nullptr; UINT ln = 0;
    if (!VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void**)&lg, &ln) || ln < sizeof(Lingua)) return L"";
    wchar_t q[64]; swprintf(q, 64, L"\\StringFileInfo\\%04x%04x\\FileDescription", lg[0].l, lg[0].c);
    wchar_t* d = nullptr; UINT dl = 0;
    if (VerQueryValueW(buf.data(), q, (void**)&d, &dl) && dl > 1 && d[0]) return d;
    return L"";
}

inline std::wstring nomeFileExe(const std::wstring& exe) {
    std::wstring f = exe.substr(exe.find_last_of(L"\\/") + 1);
    const size_t p = f.rfind(L'.');
    if (p != std::wstring::npos) f = f.substr(0, p);
    if (!f.empty() && f[0] >= L'a' && f[0] <= L'z') f[0] = (wchar_t)(f[0] - L'a' + L'A');
    return f;
}

inline std::wstring minuscolo(std::wstring s) {
    for (wchar_t& c : s) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    return s;
}

// il processo della sorgente e' ancora aperto? (e non e' un altro processo con lo stesso pid)
inline bool processoVivo(DWORD pid, const std::wstring& exeAtteso = L"") {
    if (!pid) return false;
    // SYNCHRONIZE serve a WaitForSingleObject: senza, l'attesa fallisce e un processo vivo sembrerebbe chiuso
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    // accesso negato: non possiamo provarlo morto, quindi lo teniamo vivo
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED;
    const bool vivo = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    bool stesso = true;
    if (vivo && !exeAtteso.empty()) {
        wchar_t percorso[MAX_PATH]; DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(p, 0, percorso, &n)) stesso = minuscolo(std::wstring(percorso, n)) == exeAtteso;
    }
    CloseHandle(p);
    return vivo && stesso;
}

inline std::wstring exeDiProcesso(DWORD pid) {
    if (!pid) return L"";
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return L"";
    wchar_t percorso[MAX_PATH]; DWORD n = MAX_PATH;
    std::wstring exe;
    if (QueryFullProcessImageNameW(p, 0, percorso, &n)) exe.assign(percorso, n);
    CloseHandle(p);
    return minuscolo(exe);
}

// I browser tengono il processo (e spesso la sessione) aperto anche quando la pagina non suona piu'.
// Per loro, e per le sorgenti senza processo noto, il brano resta finche' non passa un silenzio lungo.
inline bool eBrowser(const std::wstring& exeOAumid) {
    static const wchar_t* nomi[] = {L"chrome", L"msedge", L"firefox", L"brave", L"opera", L"vivaldi", L"thorium", L"librewolf"};
    std::wstring s = minuscolo(exeOAumid);
    const size_t sep = s.find_last_of(L"\\/");
    if (sep != std::wstring::npos) s.erase(0, sep + 1);
    for (const wchar_t* n : nomi) if (s.find(n) != std::wstring::npos) return true;
    return false;
}

// true se un'app ha una sessione audio aperta (anche in pausa); b compilato (senza copertina).
// Una sessione in pausa conta solo per il processo preferito (l'ultima sorgente): altrimenti tutte
// le app con l'audio aperto, anche ferme da ore, verrebbero prese per "brano in pausa".
inline bool branoDaAudio(Brano& b, DWORD preferito = 0) {
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) || !en) return false;
    IMMDevice* d = nullptr;
    Brano migliore;
    bool trovato = false;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d)) && d) {
        IAudioSessionManager2* m = nullptr;
        if (SUCCEEDED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(&m))) && m) {
            IAudioSessionEnumerator* se = nullptr;
            if (SUCCEEDED(m->GetSessionEnumerator(&se)) && se) {
                int k = 0; se->GetCount(&k);
                // prima una sessione che suona davvero; se non c'e', va bene quella in pausa della
                // stessa app (la sessione resta finche' l'app e' aperta: e' cosi' che il brano non sparisce)
                for (int j = 0; j < k && !(trovato && migliore.suona && (!preferito || migliore.pid == preferito)); j++) {
                    IAudioSessionControl* sc = nullptr;
                    if (FAILED(se->GetSession(j, &sc)) || !sc) continue;
                    AudioSessionState st = AudioSessionStateExpired; sc->GetState(&st);
                    IAudioSessionControl2* s2 = nullptr;
                    if ((st == AudioSessionStateActive || st == AudioSessionStateInactive) &&
                        SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&s2))) && s2 &&
                        s2->IsSystemSoundsSession() != S_OK) {
                        DWORD pid = 0; s2->GetProcessId(&pid);
                        const bool suona = st == AudioSessionStateActive;
                        if (pid && pid != GetCurrentProcessId() && (suona || (preferito && pid == preferito))) {
                            const std::wstring t = titoloFinestra(pid);
                            if (!t.empty()) {
                                Brano n;
                                n.c = true; n.suona = suona; n.presente = true; n.pid = pid; n.titolo = t;
                                const std::wstring exe = exeDiProcesso(pid);
                                n.exe = exe;
                                if (!exe.empty()) n.artista = descrizioneExe(exe);
                                if (n.artista.empty() && !exe.empty()) n.artista = nomeFileExe(exe);
                                const bool meglio = !trovato || (suona && !migliore.suona) ||
                                                    (suona == migliore.suona && preferito && pid == preferito && migliore.pid != preferito);
                                if (meglio) { migliore = std::move(n); trovato = true; }
                            }
                        }
                    }
                    if (s2) s2->Release();
                    sc->Release();
                }
                se->Release();
            }
            m->Release();
        }
        d->Release();
    }
    en->Release();
    if (trovato) b = std::move(migliore);
    return trovato;
}

class Lettore {
public:
    ~Lettore() { ferma(); }

    void avvia() {
        if (lavoro.joinable()) return;
        basta = false;
        lavoro = std::thread([this] { ciclo(); });
    }

    void ferma() {
        basta = true;
        if (lavoro.joinable()) lavoro.join();
    }

    // copia dello stato attuale (thread principale)
    Brano stato() { std::lock_guard<std::mutex> g(mx); return brano; }
    UINT versione() { std::lock_guard<std::mutex> g(mx); return brano.versione ^ (brano.suona ? 0x80000000u : 0) ^ (brano.c ? 0x40000000u : 0) ^ (brano.presente ? 0x20000000u : 0); }

    // comandi: li esegue il thread di lettura (che possiede la sessione)
    enum { NIENTE, PLAY_PAUSA, AVANTI, INDIETRO };
    // in coda, nell'ordine dei clic: prima un posto solo, e due "Avanti" veloci diventavano un salto (S19)
    void comando(int c) { std::lock_guard<std::mutex> g(mx); if (daFare.size() < 8) daFare.push_back(c); }

private:
    std::thread lavoro;
    std::atomic<bool> basta{false};
    std::deque<int> daFare;   // protetta da mx
    std::mutex mx;
    Brano brano;
    void* gestore = nullptr;   // IGlobalSystemMediaTransportControlsSessionManager
    std::wstring chiaveCopertina;
    int tentativi = 0;
    bool daAudio = false;   // il brano viene dalla riserva audio (nessuna sessione GSMTC)
    ULONGLONG ultimoVivo = 0;   // ultima volta che la sorgente e' stata vista viva (ms)
    ULONGLONG ultimoSuono = 0;  // ultima volta che ha suonato davvero (ms)
    ULONGLONG sparitoDa = 0;    // quando la sorgente e' sparita (coda di 8 s con l'ultimo brano)
    std::wstring branoScaduto;  // chiave del brano browser gia' scaduto: non deve tornare per altri 10 min

    static constexpr const wchar_t* NS = L"Windows.Media.Control.GlobalSystemMediaTransportControlsSession";

    void ciclo() {
        RoInitialize(RO_INIT_MULTITHREADED);
        while (!basta) {
            // musica che sembra fermarsi o sparire: si rilegge poco dopo per conferma. Le app (i browser soprattutto)
            // passano per stati di un attimo ("cambiando", sessione assente, titolo non ancora pronto): presi per buoni,
            // il notch si chiudeva e riapriva, e le barrette si fermavano (sembrava sfarfallare)
            if (!leggi(false) && !basta) { Sleep(300); leggi(true); }
            // un comando si esegue subito; poi si rilegge presto (lo stato cambia in poco tempo)
            for (int i = 0; i < 10 && !basta; i++) {
                int c = NIENTE;
                { std::lock_guard<std::mutex> g(mx); if (!daFare.empty()) { c = daFare.front(); daFare.pop_front(); } }
                if (c != NIENTE) { esegui(c); Sleep(150); break; }
                Sleep(100);
            }
        }
        abi::rilascia(gestore); gestore = nullptr;
        RoUninitialize();
    }

    bool prepara() {
        if (gestore) return true;
        static ULONGLONG tProva = 0;
        if (tProva && GetTickCount64() - tProva < 10000) return false;   // API assente: si riprova ogni 10 s
        tProva = GetTickCount64();
        HSTRING cl = nullptr; const wchar_t* nome = L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager";
        WindowsCreateString(nome, (UINT32)wcslen(nome), &cl);
        IInspectable* fab = nullptr;
        const HRESULT hr = RoGetActivationFactory(cl, __uuidof(IInspectable), (void**)&fab);
        WindowsDeleteString(cl);
        if (FAILED(hr) || !fab) return false;
        static const IID IID_Fabbrica = {0x00000035, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
        ULONG n = 0; IID* ids = nullptr; fab->GetIids(&n, &ids);
        void* stat = nullptr;
        for (ULONG i = 0; i < n && !stat; i++) if (!IsEqualIID(ids[i], IID_Fabbrica)) fab->QueryInterface(ids[i], &stat);
        CoTaskMemFree(ids); fab->Release();
        if (!stat) return false;
        void* op = nullptr;
        abi::metodo<abi::FnPtr>(stat, 6)(stat, &op);   // RequestAsync
        abi::rilascia(stat);
        void* g = abi::risultato(op, 3000);
        if (!abi::classe(g, L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager")) { abi::rilascia(g); return false; }
        gestore = g;
        return true;
    }

    // la sessione attuale (quella che Windows mostra nel suo riquadro), controllata
    void* sessione() {
        if (!prepara()) return nullptr;
        void* s = nullptr;
        abi::metodo<abi::FnPtr>(gestore, 6)(gestore, &s);   // GetCurrentSession
        if (s && !abi::classe(s, NS)) { abi::rilascia(s); s = nullptr; }
        return s;
    }

    // false: stato da confermare (la musica sembra fermarsi o sparire), non ancora preso
    bool leggi(bool conferma) {
        Brano b;
        int st = -1;
        bool proprieta = false;
        void* s = sessione();
        if (s) {
            b.c = true;
            b.presente = true;   // la sessione resta aperta anche in pausa
            HSTRING a = nullptr;
            if (SUCCEEDED(abi::metodo<abi::FnStr>(s, 6)(s, &a))) b.aumid = abi::testo(a);   // SourceAppUserModelId
            void* info = nullptr;
            abi::metodo<abi::FnPtr>(s, 9)(s, &info);   // GetPlaybackInfo
            if (abi::classe(info, L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionPlaybackInfo")) {
                abi::metodo<HRESULT (STDMETHODCALLTYPE*)(void*, int*)>(info, 7)(info, &st);   // PlaybackStatus
                b.suona = st == 4;   // Playing (1 aperta, 2 cambiando, 3 fermata, 5 in pausa)
            }
            abi::rilascia(info);
            void* op = nullptr;
            abi::metodo<abi::FnPtr>(s, 7)(s, &op);   // TryGetMediaPropertiesAsync
            void* p = abi::risultato(op);
            if (abi::classe(p, L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionMediaProperties")) {
                proprieta = true;
                HSTRING t = nullptr;
                if (SUCCEEDED(abi::metodo<abi::FnStr>(p, 6)(p, &t))) b.titolo = abi::testo(t);    // Title
                t = nullptr;
                if (SUCCEEDED(abi::metodo<abi::FnStr>(p, 9)(p, &t))) b.artista = abi::testo(t);   // Artist
                const std::wstring chiave = b.aumid + L"|" + b.titolo + L"|" + b.artista;
                // la copertina si legge quando cambia il brano; se non c'e' ancora (le app la mettono un po' dopo il
                // titolo) si riprova alle letture successive, al massimo 5 volte
                if (chiave != chiaveCopertina) { chiaveCopertina = chiave; tentativi = 0; std::lock_guard<std::mutex> g(mx); brano.copertina.clear(); brano.versione++; }
                if (tentativi < 5 && brano.copertina.empty()) {
                    tentativi++;
                    std::vector<UINT> px;
                    void* rif = nullptr;
                    abi::metodo<abi::FnPtr>(p, 15)(p, &rif);   // Thumbnail
                    if (rif) { copertina(rif, px); abi::rilascia(rif); }
                    if (!px.empty()) { std::lock_guard<std::mutex> g(mx); brano.copertina = std::move(px); brano.versione++; }
                }
            }
            abi::rilascia(p);
            abi::rilascia(s);
        }
        // sessione GSMTC assente (o in pausa): si guarda chi ha l'audio aperto, con l'audio di Windows.
        // In pausa la sessione resta "inattiva", non sparisce: la sorgente e' ancora viva.
        // Se c'e' una sessione GSMTC in pausa si tiene la sua (titolo e copertina veri), e si passa
        // all'audio di Windows solo se un'altra app sta suonando davvero.
        if (!b.c || !b.suona) {
            Brano f;
            if (branoDaAudio(f, brano.pid) && (!b.c || f.suona)) { b = std::move(f); proprieta = true; }
        }
        const ULONGLONG ora = GetTickCount64();
        if (b.c) ultimoVivo = ora;
        const std::wstring chiaveOra = b.aumid + L"|" + b.titolo + L"|" + b.artista;
        // un brano nuovo (o un'altra app) riparte da adesso col silenzio: non eredita quello della sorgente di prima.
        // Se e' la stessa chiave gia' scaduta, invece, non azzerare il silenzio: il browser la tiene in pausa per ore.
        if (!branoScaduto.empty() && chiaveOra != branoScaduto) branoScaduto.clear();
        if (b.c && (b.pid != brano.pid || b.aumid != brano.aumid || b.titolo != brano.titolo) && chiaveOra != branoScaduto) ultimoSuono = ora;
        if (b.suona) { ultimoSuono = ora; branoScaduto.clear(); }
        // Niente sessione e niente audio: se il processo della sorgente e' ancora aperto il brano resta
        // (in pausa si riprende dal dock). Sparisce quando il processo si chiude; i browser restano
        // aperti anche dopo la pagina, quindi per loro valgono 10 minuti dall'ultima volta vista viva.
        if (!b.c && brano.c && !brano.titolo.empty() && brano.pid) {
            const bool vivo = processoVivo(brano.pid, brano.exe);
            const bool scaduto = eBrowser(brano.exe) && ora - ultimoVivo > 600000;
            if (vivo && !scaduto) {
                b = brano;   // tiene titolo, artista e copertina
                b.c = true; b.suona = false; b.presente = true;
                b.versione = brano.versione;
            }
        }
        // un browser puo' tenere la sessione "inattiva" anche dopo aver fermato la pagina: dopo
        // 10 minuti di silenzio il brano sparisce lo stesso
        if (b.c && !b.suona && ultimoSuono && ora - ultimoSuono > 600000 &&
            (b.pid ? eBrowser(b.exe) : eBrowser(b.aumid))) {
            branoScaduto = chiaveOra;
            b = Brano{};
        }
        // sorgente sparita: il brano resta ancora 8 s (la testa del dock lo mostra), poi si toglie.
        // 1 = coda gia' finita: senza la sentinella la lettura di conferma la faceva ripartire da capo,
        // e il brano non spariva mai.
        if (!b.c) {
            if (sparitoDa == 0 && brano.c) sparitoDa = ora;
            if (sparitoDa > 1 && ora - sparitoDa < 8000) {
                b = brano;
                b.c = true; b.suona = false; b.presente = false;
                b.versione = brano.versione;
            } else if (sparitoDa > 1) sparitoDa = 1;
        } else sparitoDa = 0;
        // daAudio solo se il brano viene davvero dall'audio di Windows (quelli hanno il pid)
        daAudio = b.pid != 0;
        std::lock_guard<std::mutex> g(mx);
        if (b.c && brano.c && b.aumid == brano.aumid) {
            if (st == 1 || st == 2) b.suona = brano.suona;   // stato di passaggio: resta quello di prima
            if (!proprieta) { b.titolo = brano.titolo; b.artista = brano.artista; }   // titolo non arrivato in tempo
        }
        if (!conferma && ((brano.suona && !b.suona) || (brano.c && !b.c))) return false;
        if (!b.c) { if (brano.c || !brano.copertina.empty()) brano.versione++; brano.copertina.clear(); chiaveCopertina.clear(); }
        if (b.titolo != brano.titolo || b.artista != brano.artista) brano.versione++;
        if (daAudio) {   // app senza GSMTC: niente copertina (quella del brano di prima non c'entra)
            if (!brano.copertina.empty()) brano.versione++;
            brano.copertina.clear(); chiaveCopertina.clear(); b.copertina.clear();
        } else b.copertina = std::move(brano.copertina);
        b.versione = brano.versione;
        brano = std::move(b);
        return true;
    }

    void esegui(int c) {
        // senza sessione GSMTC (app chiusa o brano tenuto in pausa): tasti multimediali, che qualcuno ascolta
        void* s = daAudio ? nullptr : sessione();
        if (!s) {
            const WORD vk = c == AVANTI ? VK_MEDIA_NEXT_TRACK : c == INDIETRO ? VK_MEDIA_PREV_TRACK : VK_MEDIA_PLAY_PAUSE;
            keybd_event((BYTE)vk, 0, 0, 0);
            keybd_event((BYTE)vk, 0, KEYEVENTF_KEYUP, 0);
            return;
        }
        const int i = c == PLAY_PAUSA ? 20 : c == AVANTI ? 16 : 17;   // TryTogglePlayPause / TrySkipNext / TrySkipPrevious
        void* op = nullptr;
        abi::metodo<abi::FnPtr>(s, i)(s, &op);
        abi::attendi(op, 1000);   // da' un booleano, non un oggetto: niente GetResults
        abi::rilascia(op);
        abi::rilascia(s);
    }

    // copertina: flusso WinRT -> IStream -> WIC, ridotta a LATO x LATO (ritaglio quadrato al centro)
    static void copertina(void* rif, std::vector<UINT>& px) {
        void* op = nullptr;
        abi::metodo<abi::FnPtr>(rif, 6)(rif, &op);   // OpenReadAsync
        void* flusso = abi::risultato(op, 2000);
        if (!flusso) return;
        IStream* is = nullptr;
        CreateStreamOverRandomAccessStream((IUnknown*)flusso, IID_PPV_ARGS(&is));
        abi::rilascia(flusso);
        if (!is) return;
        IWICImagingFactory* w = nullptr;
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&w));
        IWICBitmapDecoder* dec = nullptr; IWICBitmapFrameDecode* fr = nullptr;
        IWICBitmapClipper* cl = nullptr; IWICBitmapScaler* sc = nullptr; IWICFormatConverter* cv = nullptr;
        UINT fw = 0, fh = 0;
        if (w && SUCCEEDED(w->CreateDecoderFromStream(is, nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&fw, &fh)) && fw && fh &&
            SUCCEEDED(w->CreateBitmapClipper(&cl))) {
            const UINT q = std::min(fw, fh);
            const WICRect r = {(INT)(fw - q) / 2, (INT)(fh - q) / 2, (INT)q, (INT)q};
            if (SUCCEEDED(cl->Initialize(fr, &r)) && SUCCEEDED(w->CreateBitmapScaler(&sc)) &&
                SUCCEEDED(sc->Initialize(cl, LATO, LATO, WICBitmapInterpolationModeFant)) &&
                SUCCEEDED(w->CreateFormatConverter(&cv)) &&
                SUCCEEDED(cv->Initialize(sc, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
                px.resize((size_t)LATO * LATO);
                if (FAILED(cv->CopyPixels(nullptr, LATO * 4, LATO * LATO * 4, (BYTE*)px.data()))) px.clear();
            }
        }
        for (IUnknown* u : {(IUnknown*)cv, (IUnknown*)sc, (IUnknown*)cl, (IUnknown*)fr, (IUnknown*)dec, (IUnknown*)w, (IUnknown*)is}) if (u) u->Release();
    }
};

}  // namespace musica
