// Ricerca rapida (come Spotlight): Win+Tab apre una barra di vetro al centro dello schermo. Mentre si scrive mostra
// app, pagine delle impostazioni, file (dall'indice di ricerca di Windows, in un thread a parte), il risultato dei
// calcoli e la ricerca sul web. Frecce e Invio per scegliere, Esc per chiudere.
#pragma once
#include "vetro.h"
#include "onda.h"
#include "indice.h"
#include <windowsx.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <structuredquerycondition.h>
#include <propsys.h>
#include <vector>
#include <deque>
#include <unordered_map>
#include <functional>
#include <cwctype>

namespace ricerca {

enum Tipo { T_CALCOLO, T_APP, T_IMPOSTAZIONE, T_FILE, T_WEB };

struct Risultato {
    Tipo tipo = T_APP;
    std::wstring titolo, sotto, azione, icona;   // icona: percorso per la shell ("" = simbolo disegnato)
};

// ---- calcolatrice: + - * / ^ % e parentesi, virgola o punto per i decimali ----
class Calcolo {
public:
    // Limiti (audit FW-AUDIT-027): il parser e' ricorsivo e il testo puo' arrivare incollato; qualche migliaio di
    // parentesi esauriva lo stack del thread principale (provato: 100.000 parentesi, uscita C00000FD). Un calcolo vero
    // sta comodo in 200 caratteri; ogni parentesi costa tre livelli (somma, potenza, segno): 150 = circa 50 parentesi
    static constexpr size_t LUNGO_MAX = 200;
    static constexpr int PROFONDO_MAX = 150;
    static bool valuta(const std::wstring& s, double& out) {
        if (s.size() > LUNGO_MAX) return false;
        bool cifra = false, operatore = false;
        for (wchar_t c : s) {
            if (iswdigit(c)) cifra = true;
            else if (wcschr(L"+-*/^%x()", c)) operatore = true;
            else if (c != L' ' && c != L',' && c != L'.') return false;
        }
        if (!cifra || !operatore) return false;
        Calcolo c(s);
        out = c.somma();
        c.spazi();
        return c.ok && c.p == c.s.size() && std::isfinite(out);
    }
private:
    std::wstring s; size_t p = 0; bool ok = true; int prof = 0;
    explicit Calcolo(const std::wstring& t) : s(t) {}
    void spazi() { while (p < s.size() && s[p] == L' ') p++; }
    // un livello di ricorsione in piu' (parentesi, segno, potenza): oltre il limite il calcolo non vale
    struct Livello {
        Calcolo& c; bool troppo;
        explicit Livello(Calcolo& k) : c(k), troppo(++k.prof > PROFONDO_MAX) { if (troppo) c.ok = false; }
        ~Livello() { c.prof--; }
        Livello(const Livello&) = delete; Livello& operator=(const Livello&) = delete;
    };
    double somma() {
        const Livello l(*this); if (l.troppo) return 0;
        double v = prodotto();
        for (;;) { spazi(); if (p < s.size() && (s[p] == L'+' || s[p] == L'-')) { const wchar_t o = s[p++]; const double b = prodotto(); v = o == L'+' ? v + b : v - b; } else return v; }
    }
    double prodotto() {
        double v = potenza();
        for (;;) {
            spazi();
            if (p < s.size() && (s[p] == L'*' || s[p] == L'x' || s[p] == L'/')) { const wchar_t o = s[p++]; const double b = potenza(); v = o == L'/' ? v / b : v * b; }
            else if (p < s.size() && s[p] == L'%') { p++; v /= 100; }
            else return v;
        }
    }
    double potenza() {
        const Livello l(*this); if (l.troppo) return 0;
        const double b = unario(); spazi(); if (p < s.size() && s[p] == L'^') { p++; return std::pow(b, potenza()); } return b;
    }
    double unario() {
        const Livello l(*this); if (l.troppo) return 0;
        spazi(); if (p < s.size() && s[p] == L'-') { p++; return -unario(); } if (p < s.size() && s[p] == L'+') { p++; return unario(); } return atomo();
    }
    double atomo() {
        spazi();
        if (p < s.size() && s[p] == L'(') { p++; const double v = somma(); spazi(); if (p < s.size() && s[p] == L')') p++; else ok = false; return v; }
        std::wstring n;
        while (p < s.size() && (iswdigit(s[p]) || s[p] == L'.' || s[p] == L',')) n += s[p] == L',' ? L'.' : s[p], p++;
        if (n.empty()) { ok = false; return 0; }
        // il numero va letto tutto: "1.2.3" non e' un numero (wcstod leggeva "1.2" e il resto spariva, FW-AUDIT-028)
        wchar_t* fine = nullptr;
        const double v = wcstod(n.c_str(), &fine);
        if (!fine || *fine) ok = false;
        return v;
    }
};

class Ricerca {
public:
    std::function<std::vector<std::pair<std::wstring, std::wstring>>()> elencoApp;   // nome, comando d'avvio
    std::function<std::wstring(const std::wstring&)> iconaPer;                      // comando -> sorgente icona
    std::function<void()> apriImpostazioni;                                          // impostazioni di FluidWin
    std::function<bool()> conOnda;                                                   // onda di luce accesa nelle impostazioni
    void (*registro)(const char*) = nullptr;

    bool aperta() const { return apertaOra; }

    void apri() {
        if (apertaOra) { chiudi(); return; }
        if (!v.fin) {
            if (!v.crea(L"FluidWin.Ricerca", vetro::procedura<Ricerca>, this, true)) return;
            InitializeCriticalSection(&cs);
            evento = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            CloseHandle(CreateThread(nullptr, 0, lavoratore, this, 0, nullptr));
        }
        v.aggiornaTema();
        const RECT a = vetro::areaPrincipale();
        v.dpi = vetro::dpiMonitor(MonitorFromPoint({a.left, a.top}, MONITOR_DEFAULTTOPRIMARY));
        const float d = v.dpi;
        if (!fTesto) {
            fTesto = v.formato(21 * d);
            fTitolo = v.formato(14 * d, DWRITE_FONT_WEIGHT_MEDIUM);
            fSotto = v.formato(11.5f * d);
            fSezione = v.formato(11 * d, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        }
        app = elencoApp ? elencoApp() : std::vector<std::pair<std::wstring, std::wstring>>{};
        testo.clear(); risultati.clear(); file.clear(); sel = 0; sopra = -1; selUtente = false; saltaBasso = false;
        posCursore = ancoraSelezione = 0; trascinaTesto = false;
        // (il mouse di adesso: un primo WM_MOUSEMOVE della finestra che cresce sotto il puntatore fermo non e' una
        // scelta, R20261121-124830 su S1 del giro 2)
        { POINT pm{}; GetCursorPos(&pm); ultimoMouse = (DWORD)MAKELONG((short)pm.x, (short)pm.y); }
        // una ricerca della sessione di prima ancora in corso non vale piu' (prima i suoi file arrivavano nella sessione
        // nuova vuota, R20261121-002818-S15)
        InterlockedIncrement(&generazione); KillTimer(v.fin, 3);   // (3: la ricerca in attesa dopo l'ultimo tasto)
        // icone dei file: oltre 300 si ricomincia (prima la cache cresceva per tutta la sessione, S17). Sotto cs: il
        // thread delle icone la legge; quelle ancora in lavorazione restano segnate (nullptr) e si rifanno
        EnterCriticalSection(&cs);
        if (icone.size() > 300 && iconeDaFare.empty() && !iconeInCorso) { for (auto& [k, b] : icone) if (b) b->Release(); icone.clear(); }
        LeaveCriticalSection(&cs);
        larg = (int)std::lround(680 * d);
        x = (a.left + a.right - larg) / 2; y = a.top + (int)std::lround((a.bottom - a.top) * 0.22);
        primaDi = GetForegroundWindow();
        apertaOra = true; chiudendo = false; tAnim = adesso(); ripreso = false;
        scalaW = 0.80; spostaY = 16 * d;   // come al primo fotogramma dell'animazione
        v.alfa(0);
        ridimensiona();
        // onda (goccia d'acqua e luce sui bordi), appena sotto la ricerca; i suoi fotogrammi danno anche il ritmo al
        // riquadro. Prima di mostrare la ricerca: l'onda fotografa lo schermo com'e' adesso, senza di lei
        if (!conOnda || conOnda()) {
            const double t1 = adesso();
            onda.avvisa = v.fin; onda.battito = true;
            onda.apri(vetro::areaPrincipale(), {x + larg / 2, y + (int)std::lround(ALTO_BARRA * d / 2)}, d, v.fin);
            if (registro && adesso() - t1 > 0.008) { char b[80]; snprintf(b, sizeof(b), "ricerca: foto per l'onda %.1f ms", (adesso() - t1) * 1000); registro(b); }
        }
        ShowWindow(v.fin, SW_SHOW);
        prendiFuoco();
        vetro::battito(v.fin, 1);    // animazione del riquadro (se l'onda non c'e', o tra un battito e l'altro)
        SetTimer(v.fin, 2, 530, nullptr);   // cursore lampeggiante
        passoRiquadro();
    }

    void chiudi(bool restituisciFuoco = true) {
        if (!apertaOra) return;
        apertaOra = false; chiudendo = true; tAnim = adesso();
        KillTimer(v.fin, 2);
        onda.chiudi();
        // il riquadro sfuma salendo un poco e restringendosi (sotto nessun clic: e' gia' chiusa)
        vetro::battito(v.fin, 1);
        if (restituisciFuoco && primaDi && IsWindow(primaDi) && IsWindowVisible(primaDi)) SetForegroundWindow(primaDi);
        passoRiquadro();
    }

    bool messaggio(HWND hw, UINT m, WPARAM w, LPARAM l, LRESULT& r) {
        r = 0;
        if (m == onda.messaggio) {
            if (w == 1) { onda.battitoRicevuto(); passoRiquadro(); } else onda.controlla();
            return true;
        }
        // mentre sfuma e' gia' chiusa: niente clic ne' tasti
        if (chiudendo && ((m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || m == WM_KEYDOWN || m == WM_CHAR)) return true;
        switch (m) {
            case WM_TIMER:
                if (w == 1) { passoRiquadro(); return true; }
                if (w == 2) cursore = !cursore;
                if (w == 3) { KillTimer(v.fin, 3); chiediFile(); }
                if (w == 4) { raccogliIcone(); }
                disegna();
                return true;
            case WM_PAINT: disegna(); return true;
            case WM_APP + 1: {   // risultati dei file dal thread
                if (!consegna::riprendi(hw, m, (const void*)l)) return true;   // (non consegnato dal thread: ignorato)
                auto* lista = (std::vector<Risultato>*)l;
                if ((LONG)w == generazione && apertaOra) { file = std::move(*lista); componi(); }
                delete lista;
                return true;
            }
            case WM_CHAR: {
                // (AltGr arriva come Ctrl+Alt: su una tastiera italiana '@', '#', '[' e ']' sono WM_CHAR con Ctrl
                // premuto e cosi' sparivano, cercare un indirizzo email o una [cartella] era impossibile)
                if (w < 32 || w == 127 ||
                    ((GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000))) { saltaBasso = false; return true; }
                const wchar_t c = (wchar_t)w;
                if (IS_HIGH_SURROGATE(c)) {
                    // il tetto si misura su quello che resta: se la selezione e' di due unita' il carattere ci sta
                    // (prima la selezione veniva cancellata e il carattere scartato lo stesso)
                    const size_t restante = testo.size() - (haSelezione() ? fineSelezione() - inizioSelezione() : 0);
                    saltaBasso = restante + 2 > 512;
                    if (!saltaBasso) {
                        eliminaSelezione();
                        testo.insert(posCursore, 1, c);
                        ++posCursore; ancoraSelezione = posCursore;
                        cambiato();   // (se il basso non arriva, il testo e la ricerca restano lo stesso in pari)
                    }
                    return true;
                }
                if (IS_LOW_SURROGATE(c)) {
                    const bool ok = !saltaBasso && posCursore > 0 && IS_HIGH_SURROGATE(testo[posCursore - 1]);
                    saltaBasso = false;
                    if (ok) {
                        testo.insert(posCursore, 1, c);
                        ++posCursore; ancoraSelezione = posCursore;
                        cambiato();
                    }
                    return true;
                }
                saltaBasso = false;
                // (con una selezione attiva il carattere prima del cursore puo' farne parte: la selezione la toglie
                // inserisci(), qui non si tocca nulla o si cancellerebbe un carattere fuori posto)
                if (!haSelezione() && posCursore > 0 && IS_HIGH_SURROGATE(testo[posCursore - 1])) {
                    testo.erase(posCursore - 1, 1); --posCursore; ancoraSelezione = posCursore;   // (meta' rimasta sola)
                }
                inserisci(std::wstring(1, c));
                return true;
            }
            case WM_COPY: copiaSelezione(false); return true;
            case WM_CUT: copiaSelezione(true); return true;
            case WM_PASTE: incolla(); return true;
            case WM_CLEAR: if (haSelezione()) { eliminaSelezione(); cambiato(); } return true;
            case WM_KEYDOWN: tasto(w); return true;
            case WM_MOUSEMOVE: {
                if (trascinaTesto && (w & MK_LBUTTON)) {
                    posCursore = posizioneDaX((float)GET_X_LPARAM(l));
                    disegna();
                    return true;
                }
                const int s = rigaIn(GET_X_LPARAM(l), GET_Y_LPARAM(l));
                // (scelta dell'utente solo se il mouse si e' mosso davvero: la finestra che cresce sotto il mouse fermo
                // manda anche lei WM_MOUSEMOVE)
                const DWORD mp = GetMessagePos(); const bool mosso = mp != ultimoMouse; ultimoMouse = mp;
                // (un movimento vero dentro la riga gia' evidenziata e' una scelta anche lui, R20261121-124830-S2)
                if (s >= 0 && mosso && !selUtente) { sel = s; selUtente = true; }
                if (s != sopra) { sopra = s; if (s >= 0) { sel = s; if (mosso) selUtente = true; } disegna(); }
                return true;
            }
            case WM_LBUTTONDOWN: {
                const int mx = GET_X_LPARAM(l), my = GET_Y_LPARAM(l);
                if (my >= 0 && my < (int)(ALTO_BARRA * v.dpi) && mx >= (int)(54 * v.dpi) && mx < v.W - (int)(24 * v.dpi)) {
                    SetFocus(hw);
                    posCursore = posizioneDaX((float)mx);
                    ancoraSelezione = posCursore;
                    trascinaTesto = true;
                    SetCapture(hw);
                    cursore = true;
                    disegna();
                    return true;
                }
                return true;
            }
            case WM_LBUTTONUP: {
                if (trascinaTesto) {
                    trascinaTesto = false;
                    ReleaseCapture();
                    return true;
                }
                const int s = rigaIn(GET_X_LPARAM(l), GET_Y_LPARAM(l)); if (s >= 0) esegui(s); return true;
            }
            case WM_CAPTURECHANGED:
                // (la cattura del mouse presa da un'altra finestra, un UAC, Alt+Tab: senza questo il trascinamento
                // restava segnato e il clic dopo lo consumava, le righe non si aprivano piu')
                if (trascinaTesto) { trascinaTesto = false; cursore = true; disegna(); }
                return true;
            case WM_ACTIVATE:
                if (LOWORD(w) == WA_INACTIVE && apertaOra) {
                    // Appena aperta, il primo piano preso agganciandosi all'app di prima a volte torna a lei subito
                    // dopo lo sgancio (una volta su due nelle prove): non e' l'utente che ha cliccato altrove, si
                    // riprende (una volta sola) invece di chiudersi
                    if (agganciata && !ripreso && adesso() - tAnim < 0.3 && GetForegroundWindow() == primaDi) {
                        ripreso = true;
                        if (registro) registro("ricerca: primo piano tornato all'app di prima, lo riprende");
                        PostMessageW(v.fin, WM_APP + 2, 0, 0);
                        return true;
                    }
                    if (registro) {
                        char b[200]; wchar_t c[64] = L"", c2[64] = L""; GetClassNameW((HWND)l, c, 64);
                        HWND fg = GetForegroundWindow(); GetClassNameW(fg, c2, 64);
                        snprintf(b, sizeof(b), "ricerca: chiusa, attivata %p (%ls), in primo piano %p (%ls), primaDi %p, aggancio %d",
                                 (void*)l, c, (void*)fg, c2, (void*)primaDi, (int)agganciata);
                        registro(b);
                    }
                    chiudi(false);
                }
                return true;
            case WM_CLOSE: chiudi(); return true;
            case WM_APP + 2: if (apertaOra) prendiFuoco(); return true;
        }
        return false;
    }

private:
    vetro::Finestra v;
    IDWriteTextFormat *fTesto = nullptr, *fTitolo = nullptr, *fSotto = nullptr, *fSezione = nullptr;
    std::wstring testo;
    std::vector<std::pair<std::wstring, std::wstring>> app;
    std::vector<Risultato> risultati, file;
    int sel = 0, sopra = -1, larg = 0, x = 0, y = 0;
    size_t posCursore = 0, ancoraSelezione = 0;
    DWORD ultimoMouse = 0;
    bool saltaBasso = false;   // WM_CHAR: la prima meta' di un carattere non entrata, si scarta anche la seconda
    bool selUtente = false;   // sel scelta con frecce o mouse (non la prima riga data da sola: vedi componi)
    bool trascinaTesto = false;   // selezione del testo con il mouse nella barra
    bool apertaOra = false, cursore = true;
    HWND primaDi = nullptr;
    onda::Onda onda;
    // animazione del riquadro: all'apertura si allarga da una pillola piu' stretta con un piccolo rimbalzo, salendo
    // di poco e apparendo; alla chiusura sfuma salendo e restringendosi, poi si nasconde
    bool chiudendo = false;
    double tAnim = 0;
    double scalaW = 1, spostaY = 0;   // larghezza (frazione) e spostamento verticale (px) di adesso
    static constexpr double DURATA_APRI = 0.42, DURATA_CHIUDI = 0.16;

    static double adesso() {
        static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
        LARGE_INTEGER c; QueryPerformanceCounter(&c); return (double)c.QuadPart / f.QuadPart;
    }

    void passoRiquadro() {
        if (!apertaOra && !chiudendo) return;
        const float d = v.dpi;
        const double e = adesso() - tAnim;
        double a;
        bool finita;
        if (apertaOra) {
            const double m = vetro::molla(e / DURATA_APRI);
            scalaW = 0.80 + 0.20 * m;
            spostaY = (1 - m) * 16 * d;
            a = vetro::uscita(e / 0.15);
            finita = e >= DURATA_APRI;
            if (finita) { scalaW = 1; spostaY = 0; a = 1; }
        } else {
            const double k = vetro::uscita(e / DURATA_CHIUDI);
            scalaW = 1 - 0.06 * k;
            spostaY = -8 * d * k;
            a = 1 - k;
            finita = e >= DURATA_CHIUDI;
        }
        ridimensiona();
        v.alfa(a);
        disegna();
        if (!finita) return;
        vetro::fermaBattito(v.fin, 1);
        onda.battito = false;
        if (chiudendo) { chiudendo = false; ShowWindow(v.fin, SW_HIDE); scalaW = 1; spostaY = 0; }
    }
    volatile LONG generazione = 0;
    // thread per i file e le icone
    CRITICAL_SECTION cs{};
    HANDLE evento = nullptr;
    std::wstring richiesta; LONG genRichiesta = -1;
    std::deque<std::wstring> iconeDaFare;
    int iconeInCorso = 0;   // icone gia' prese dal thread e non ancora consegnate (sotto cs, FW-AUDIT-018)
    struct Pixel { std::wstring chiave; int w = 0, h = 0; std::vector<UINT> px; };
    std::vector<Pixel> iconePronte;
    std::unordered_map<std::wstring, ID2D1Bitmap*> icone;   // nullptr = in arrivo o non disponibile

    static constexpr float ALTO_BARRA = 64, ALTO_RIGA = 48;

    bool agganciata = false, ripreso = false;
    void prendiFuoco() {
        if (!ripreso) agganciata = false;
        SetForegroundWindow(v.fin);
        if (GetForegroundWindow() == v.fin) return;
        agganciata = true;
        HWND fg = GetForegroundWindow();
        const DWORD a = fg ? GetWindowThreadProcessId(fg, nullptr) : 0, b = GetCurrentThreadId();
        // (mai agganciati a un'app che non risponde: il suo input bloccato bloccherebbe anche quello di FluidWin)
        if (a && a != b && !IsHungAppWindow(fg) && AttachThreadInput(b, a, TRUE)) { SetForegroundWindow(v.fin); SetFocus(v.fin); AttachThreadInput(b, a, FALSE); }
    }

    void ridimensiona() {
        const float d = v.dpi;
        const int righe = (int)risultati.size();
        const int h = (int)std::lround((ALTO_BARRA + (righe ? 10 + righe * ALTO_RIGA + 8 : 0)) * d);
        const int w = (int)std::lround(larg * scalaW);
        v.posiziona(x + (larg - w) / 2, y + (int)std::lround(spostaY), w, h, HWND_TOPMOST);
    }

    size_t inizioSelezione() const { return std::min(posCursore, ancoraSelezione); }
    size_t fineSelezione() const { return std::max(posCursore, ancoraSelezione); }
    bool haSelezione() const { return posCursore != ancoraSelezione; }

    IDWriteTextLayout* layoutTesto() const {
        if (!v.fdw || !fTesto) return nullptr;
        IDWriteTextLayout* l = nullptr;
        const float largezza = std::max(1.0f, v.W - 78 * v.dpi);
        if (FAILED(v.fdw->CreateTextLayout(testo.c_str(), (UINT32)testo.size(), fTesto, largezza,
                                           ALTO_BARRA * v.dpi, &l))) return nullptr;
        return l;
    }

    size_t unitaPrima(size_t p) const {
        if (p == 0) return 0;
        --p;
        if (p > 0 && IS_LOW_SURROGATE(testo[p]) && IS_HIGH_SURROGATE(testo[p - 1])) --p;
        return p;
    }
    size_t unitaDopo(size_t p) const {
        if (p >= testo.size()) return testo.size();
        ++p;
        if (p < testo.size() && IS_LOW_SURROGATE(testo[p]) && IS_HIGH_SURROGATE(testo[p - 1])) ++p;
        return p;
    }
    size_t inizioParola(size_t p) const {
        while (p > 0 && iswspace(testo[p - 1])) p = unitaPrima(p);
        while (p > 0 && !iswspace(testo[p - 1])) p = unitaPrima(p);
        return p;
    }
    size_t fineParola(size_t p) const {
        while (p < testo.size() && iswspace(testo[p])) p = unitaDopo(p);
        while (p < testo.size() && !iswspace(testo[p])) p = unitaDopo(p);
        return p;
    }

    bool eliminaSelezione() {
        if (!haSelezione()) return false;
        const size_t a = inizioSelezione(), b = fineSelezione();
        testo.erase(a, b - a);
        posCursore = ancoraSelezione = a;
        cursore = true;
        return true;
    }

    void inserisci(const std::wstring& s) {
        const bool sostituito = eliminaSelezione();
        std::wstring add;
        for (size_t i = 0; i < s.size();) {
            if (s[i] < 32) { ++i; continue; }
            if (IS_HIGH_SURROGATE(s[i])) {
                if (i + 1 >= s.size() || !IS_LOW_SURROGATE(s[i + 1])) { ++i; continue; }
                if (add.size() + 2 <= 512 - testo.size()) { add += s[i]; add += s[i + 1]; }
                i += 2;
            } else if (!IS_LOW_SURROGATE(s[i])) {
                if (add.size() + 1 <= 512 - testo.size()) add += s[i];
                ++i;
            } else ++i;
        }
        if (add.empty()) {
            if (sostituito) cambiato();
            return;
        }
        testo.insert(posCursore, add);
        posCursore += add.size();
        ancoraSelezione = posCursore;
        cambiato();
    }

    bool copiaSelezione(bool taglia) {
        if (!haSelezione()) return false;
        const std::wstring s = testo.substr(inizioSelezione(), fineSelezione() - inizioSelezione());
        if (s.empty() || !OpenClipboard(v.fin)) return false;
        EmptyClipboard();
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
        if (!h) { CloseClipboard(); return false; }
        if (wchar_t* p = (wchar_t*)GlobalLock(h)) {
            std::copy(s.begin(), s.end(), p);
            p[s.size()] = 0;
            GlobalUnlock(h);
        } else { GlobalFree(h); CloseClipboard(); return false; }
        if (!SetClipboardData(CF_UNICODETEXT, h)) { GlobalFree(h); CloseClipboard(); return false; }
        CloseClipboard();
        if (taglia && eliminaSelezione()) cambiato();
        return true;
    }

    bool incolla() {
        if (!OpenClipboard(v.fin)) return false;
        std::wstring s;
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) if (const wchar_t* p = (const wchar_t*)GlobalLock(h)) {
            const size_t n = std::min<size_t>(GlobalSize(h) / sizeof(wchar_t), 4096);
            for (size_t i = 0; i < n && p[i] && s.size() < 512;) {
                if (p[i] < 32) { ++i; continue; }
                if (IS_HIGH_SURROGATE(p[i])) {
                    if (i + 1 >= n || !IS_LOW_SURROGATE(p[i + 1])) { ++i; continue; }   // (alta sola: si scarta e si va avanti)
                    if (s.size() + 2 <= 512) { s += p[i]; s += p[i + 1]; }
                    i += 2;
                } else if (!IS_LOW_SURROGATE(p[i])) { s += p[i++]; }
                else ++i;
            }
            GlobalUnlock(h);
        }
        CloseClipboard();
        if (s.empty()) return false;
        inserisci(s);
        return true;
    }

    size_t posizioneDaX(float x) {
        if (!fTesto) return testo.size();
        const float d = v.dpi;
        const float rel = std::max(0.0f, x - 54 * d);
        if (IDWriteTextLayout* l = layoutTesto()) {
            BOOL trailing = FALSE, inside = FALSE;
            DWRITE_HIT_TEST_METRICS m{};
            if (SUCCEEDED(l->HitTestPoint(rel, ALTO_BARRA * d / 2, &trailing, &inside, &m))) {
                size_t p = (size_t)m.textPosition + (trailing ? m.length : 0);
                l->Release();
                if (p > testo.size()) p = testo.size();
                if (p > 0 && p < testo.size() && IS_LOW_SURROGATE(testo[p]) && IS_HIGH_SURROGATE(testo[p - 1])) --p;
                return p;
            }
            l->Release();
        }
        size_t migliore = 0;
        float distanza = 1e30f;
        for (size_t i = 0;; i = unitaDopo(i)) {
            const float w = v.larghezza(testo.substr(0, i), fTesto);
            const float q = std::fabs(w - rel);
            if (q < distanza) { distanza = q; migliore = i; }
            if (i >= testo.size()) break;
        }
        if (migliore > 0 && migliore < testo.size() && IS_LOW_SURROGATE(testo[migliore]) && IS_HIGH_SURROGATE(testo[migliore - 1])) --migliore;
        return migliore;
    }

    float xDaPosizione(size_t p) {
        if (IDWriteTextLayout* l = layoutTesto()) {
            FLOAT x = 0, y = 0;
            DWRITE_HIT_TEST_METRICS m{};
            if (SUCCEEDED(l->HitTestTextPosition((UINT32)std::min(p, testo.size()), FALSE, &x, &y, &m))) {
                l->Release(); return x;
            }
            l->Release();
        }
        return testo.empty() ? 0.0f : v.larghezza(testo.substr(0, std::min(p, testo.size())), fTesto);
    }

    void tasto(WPARAM k) {
        // (AltGr arriva come Ctrl+Alt: una lettera che ne esce non e' un Ctrl+lettera)
        const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0 && !alt;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (k == VK_ESCAPE) {
            if (haSelezione()) { ancoraSelezione = posCursore; cursore = true; disegna(); }
            else if (testo.empty()) chiudi();
            else { testo.clear(); posCursore = ancoraSelezione = 0; cambiato(); }
            return;
        }
        if (ctrl && k == 'A') {
            posCursore = testo.size(); ancoraSelezione = 0; cursore = true; disegna(); return;
        }
        if ((ctrl && k == 'C') || (ctrl && k == VK_INSERT)) { copiaSelezione(false); return; }
        if ((ctrl && k == 'X') || (shift && k == VK_DELETE)) { copiaSelezione(true); return; }
        if ((ctrl && k == 'V') || (shift && k == VK_INSERT)) { incolla(); return; }
        if (k == VK_LEFT || k == VK_RIGHT || k == VK_HOME || k == VK_END) {
            if (haSelezione() && !shift && (k == VK_LEFT || k == VK_RIGHT)) {
                posCursore = k == VK_LEFT || k == VK_HOME ? inizioSelezione() : fineSelezione();
                ancoraSelezione = posCursore;
            } else {
                size_t p = posCursore;
                if (k == VK_LEFT) p = ctrl ? inizioParola(p) : unitaPrima(p);
                else if (k == VK_RIGHT) p = ctrl ? fineParola(p) : unitaDopo(p);
                else if (k == VK_HOME) p = 0;
                else p = testo.size();
                posCursore = p;
                if (!shift) ancoraSelezione = p;
            }
            cursore = true; disegna(); return;
        }
        if (k == VK_BACK || k == VK_DELETE) {
            if (haSelezione()) { eliminaSelezione(); cambiato(); return; }
            if (k == VK_BACK) {
                const size_t p = ctrl ? inizioParola(posCursore) : unitaPrima(posCursore);
                if (p < posCursore) { testo.erase(p, posCursore - p); posCursore = ancoraSelezione = p; cambiato(); }
            } else {
                const size_t p = ctrl ? fineParola(posCursore) : unitaDopo(posCursore);
                if (p > posCursore) { testo.erase(posCursore, p - posCursore); ancoraSelezione = posCursore; cambiato(); }
            }
            return;
        }
        if (k == VK_DOWN && !risultati.empty()) { sel = (sel + 1) % (int)risultati.size(); selUtente = true; disegna(); }
        else if (k == VK_UP && !risultati.empty()) { sel = (sel - 1 + (int)risultati.size()) % (int)risultati.size(); selUtente = true; disegna(); }
        else if (k == VK_RETURN) esegui(sel);
    }

    void cambiato() {
        cursore = true; SetTimer(v.fin, 2, 530, nullptr);
        selUtente = false; sel = 0;   // testo nuovo: torna la prima riga (la scelta di prima era per l'altro testo)
        InterlockedIncrement(&generazione);
        file.clear();
        componi();
        // i file si cercano quando si smette di scrivere per un attimo
        KillTimer(v.fin, 3);
        if (testo.size() >= 2) SetTimer(v.fin, 3, 180, nullptr);
    }

    static std::wstring minuscolo(std::wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; }

    static int punteggio(const std::wstring& nome, const std::wstring& q) {
        const std::wstring n = minuscolo(nome);
        const size_t p = n.find(q);
        if (p == std::wstring::npos) return -1;
        if (p == 0) return 3;
        if (n[p - 1] == L' ' || n[p - 1] == L'-') return 2;
        return 1;
    }

    void componi() {
        // la voce scelta con le frecce si ritrova per tipo e azione, non per numero di riga: i file che arrivano dopo
        // entrano prima di "Cerca sul web", e Invio apriva un file al suo posto (R20261121-002818-S9)
        // Solo una scelta vera (frecce o mouse): la prima riga data da sola resta la prima. Prima anche quella si
        // ritrovava per tipo, e se in attesa dei file c'era solo "Cerca sul web", Invio mandava al browser il nome del
        // file appena trovato (R20261121-120822-S1)
        const bool scelta = selUtente && sel >= 0 && sel < (int)risultati.size();
        if (!selUtente) sel = 0;
        const int tipoScelto = scelta ? (int)risultati[sel].tipo : -1;
        const std::wstring azioneScelta = scelta ? risultati[sel].azione : L"";
        risultati.clear();
        const size_t a = testo.find_first_not_of(L' '), b = testo.find_last_not_of(L' ');
        std::wstring q = a == std::wstring::npos ? L"" : testo.substr(a, b - a + 1);   // (senza spazi ai lati, in un passo)
        if (!q.empty()) {
            const std::wstring ql = minuscolo(q);
            double val;
            if (Calcolo::valuta(q, val)) {
                wchar_t b[64]; swprintf(b, 64, L"%.10g", val);
                std::wstring s = b; const wchar_t vg = testi::virgola(); for (auto& c : s) if (c == L'.') c = vg;   // (virgola in italiano, spagnolo...)
                risultati.push_back({T_CALCOLO, L"= " + s, testi::t(L"Invio per copiare il risultato", L"Enter to copy the result"), s, L""});
            }
            // app: prima chi inizia con il testo
            std::vector<std::pair<int, size_t>> trovate;
            for (size_t i = 0; i < app.size(); i++) { const int p = punteggio(app[i].first, ql); if (p > 0) trovate.push_back({p, i}); }
            std::stable_sort(trovate.begin(), trovate.end(), [](auto& a, auto& b) { return a.first > b.first; });
            for (size_t i = 0; i < trovate.size() && i < 5; i++) {
                const auto& a = app[trovate[i].second];
                const std::wstring sorgente = iconaPer ? iconaPer(a.second) : a.second;
                risultati.push_back({T_APP, a.first, testi::t(L"App", L"App"), a.second, sorgente});
            }
            int n = 0;
            for (const auto& s : pagine()) {
                if (n >= 3) break;
                if (punteggio(s.titolo, ql) > 0 || minuscolo(s.sotto).find(ql) != std::wstring::npos) { Risultato r = s; r.sotto = testi::t(L"Impostazioni", L"Settings"); risultati.push_back(r); n++; }
            }
            // i file che entrano: la barra resta dentro tre quarti dello schermo (con 8 file, piu' app, impostazioni e
            // web, su uno schermo basso usciva di sotto). Una riga resta per la ricerca sul web
            {
                MONITORINFO mi{}; mi.cbSize = sizeof(mi);
                const bool ok = GetMonitorInfoW(MonitorFromWindow(v.fin, MONITOR_DEFAULTTONEAREST), &mi);
                const float alto = ok ? (mi.rcWork.bottom - mi.rcWork.top) / v.dpi * 0.75f : 1000;
                const int righe = std::max(0, (int)((alto - ALTO_BARRA - 18) / ALTO_RIGA));
                const int posto = std::max(0, righe - (int)risultati.size() - 1);
                for (size_t i = 0; i < file.size() && (int)i < posto; i++) risultati.push_back(file[i]);
            }
            risultati.push_back({T_WEB, testi::t(L"Cerca “", L"Search “") + testi::isola(q) + testi::t(L"” sul web", L"” on the web"),
                                 testi::t(L"Nel browser predefinito", L"In the default browser"), q, L""});
        }
        sel = std::clamp(sel, 0, std::max(0, (int)risultati.size() - 1));
        if (scelta) for (int i = 0; i < (int)risultati.size(); i++) if ((int)risultati[i].tipo == tipoScelto && risultati[i].azione == azioneScelta) { sel = i; break; }
        if (risultati.empty()) sel = 0;
        sopra = -1;
        chiediIcone();
        ridimensiona();
        disegna();
    }

    // icone che mancano: al thread
    void chiediIcone() {
        bool nuove = false;
        EnterCriticalSection(&cs);
        for (const auto& r : risultati) if (!r.icona.empty() && !icone.count(r.icona)) { icone[r.icona] = nullptr; iconeDaFare.push_back(r.icona); nuove = true; }
        LeaveCriticalSection(&cs);
        if (nuove) { SetEvent(evento); SetTimer(v.fin, 4, 50, nullptr); }
    }

    // render target ricreato (vetro::Finestra::giroRt): le icone del vecchio non valgono, si rifanno (FW-AUDIT-012)
    unsigned giroIcone = 0;
    void controllaTarget() {
        if (giroIcone == v.giroRt) return;
        giroIcone = v.giroRt;
        for (auto& [k, b] : icone) if (b) b->Release();
        icone.clear();
        chiediIcone();
    }

    void chiediFile() {
        if (!apertaOra || testo.size() < 2) return;
        EnterCriticalSection(&cs); richiesta = testo; genRichiesta = generazione; LeaveCriticalSection(&cs);
        SetEvent(evento);
    }

    void raccogliIcone() {
        std::vector<Pixel> arrivate;
        EnterCriticalSection(&cs); arrivate.swap(iconePronte); const bool finite = iconeDaFare.empty() && !iconeInCorso; LeaveCriticalSection(&cs);
        for (auto& p : arrivate) {
            if (p.px.empty() || !v.rt) continue;
            ID2D1Bitmap* b = nullptr;
            v.rt->CreateBitmap(D2D1::SizeU(p.w, p.h), p.px.data(), p.w * 4,
                               D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &b);
            // la stessa icona puo' arrivare due volte (chiesta di nuovo dopo la ricreazione del target mentre la prima
            // era in lavorazione): quella vecchia si rilascia, prima si perdeva (R20261113-010114-S4)
            ID2D1Bitmap*& posto = icone[p.chiave];
            if (posto) posto->Release();
            posto = b;
        }
        if (finite && arrivate.empty()) KillTimer(v.fin, 4);
    }

    void esegui(int i) {
        if (i < 0 || i >= (int)risultati.size()) return;
        const Risultato r = risultati[i];
        chiudi(false);
        switch (r.tipo) {
            case T_CALCOLO:
                if (OpenClipboard(v.fin)) {
                    EmptyClipboard();
                    const size_t n = (r.azione.size() + 1) * sizeof(wchar_t);
                    if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n)) { memcpy(GlobalLock(g), r.azione.c_str(), n); GlobalUnlock(g); SetClipboardData(CF_UNICODETEXT, g); }
                    CloseClipboard();
                }
                if (primaDi && IsWindow(primaDi)) SetForegroundWindow(primaDi);
                break;
            case T_WEB: {
                // tutta la stringa in UTF-8 in una volta, poi in percentuale: prima un carattere alla volta, e le emoji o
                // gli ideogrammi fuori dal piano base (due wchar_t) diventavano caratteri sostitutivi (S20)
                std::wstring u = L"https://www.google.com/search?q=";
                const int n8 = WideCharToMultiByte(CP_UTF8, 0, r.azione.c_str(), (int)r.azione.size(), nullptr, 0, nullptr, nullptr);
                std::string b8(n8 > 0 ? n8 : 0, '\0');
                if (n8 > 0) WideCharToMultiByte(CP_UTF8, 0, r.azione.c_str(), (int)r.azione.size(), b8.data(), n8, nullptr, nullptr);
                for (unsigned char c : b8) {
                    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) u += (wchar_t)c;
                    else if (c == ' ') u += L'+';
                    else { wchar_t h[4]; swprintf(h, 4, L"%%%02X", c); u += h; }
                }
                ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                break;
            }
            default:
                if (r.azione == L"*fluidwin") { if (apriImpostazioni) apriImpostazioni(); }
                else ShellExecuteW(nullptr, L"open", r.azione.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    int rigaIn(int px, int py) const {
        const float d = v.dpi, y0 = (ALTO_BARRA + 10) * d;
        if (py < y0 || px < 8 * d || px > v.W - 8 * d) return -1;
        const int i = (int)((py - y0) / (ALTO_RIGA * d));
        return i < (int)risultati.size() ? i : -1;
    }

    void disegna() {
        if (!apertaOra && !chiudendo) return;
        controllaTarget();
        if (!v.inizia()) return;
        const float d = v.dpi, W = (float)v.W;
        const D2D1_COLOR_F ink = v.inchiostro(), tenue = v.inchiostro(0.55f);
        // lente
        v.pen->SetColor(tenue);
        const float lx = 30 * d, ly = ALTO_BARRA * d / 2;
        v.rt->DrawEllipse({{lx - 1.5f * d, ly - 1.5f * d}, 7.5f * d, 7.5f * d}, v.pen, 2.0f * d);
        v.rt->DrawLine({lx + 4 * d, ly + 4 * d}, {lx + 9 * d, ly + 9 * d}, v.pen, 2.2f * d);
        const D2D1_RECT_F rt = {54 * d, 0, W - 24 * d, ALTO_BARRA * d};
        if (haSelezione()) {
            const size_t a = inizioSelezione(), b = fineSelezione();
            bool disegnata = false;
            if (IDWriteTextLayout* l = layoutTesto()) {
                UINT32 quante = 0;
                l->HitTestTextRange((UINT32)a, (UINT32)(b - a), 0, 0, nullptr, 0, &quante);
                if (quante) {
                    std::vector<DWRITE_HIT_TEST_METRICS> m(quante);
                    UINT32 lette = 0;
                    if (SUCCEEDED(l->HitTestTextRange((UINT32)a, (UINT32)(b - a), 0, 0, m.data(), quante, &lette))) {
                        v.pen->SetColor(D2D1::ColorF(0.18f, 0.48f, 0.92f, 0.42f));
                        for (UINT32 i = 0; i < lette; i++) {
                            const float x = rt.left + m[i].left;
                            v.rt->FillRectangle({x, m[i].top, x + m[i].width, m[i].top + m[i].height}, v.pen);
                        }
                        disegnata = true;
                    }
                }
                l->Release();
            }
            if (!disegnata) {
                const float xa = rt.left + std::min(rt.right - rt.left, xDaPosizione(a));
                const float xb = rt.left + std::min(rt.right - rt.left, xDaPosizione(b));
                if (xb > xa) {
                    v.pen->SetColor(D2D1::ColorF(0.18f, 0.48f, 0.92f, 0.42f));
                    v.rt->FillRectangle({xa, ly - 14 * d, xb, ly + 14 * d}, v.pen);
                }
            }
        }
        if (testo.empty()) v.testo(testi::t(L"Cerca app, file, impostazioni…", L"Search apps, files, settings…"), fTesto, rt, tenue);
        else v.testo(testo, fTesto, rt, ink);
        if (cursore) {
            const float cx = rt.left + std::min(rt.right - rt.left, xDaPosizione(posCursore)) + 1.5f * d;
            v.pen->SetColor(D2D1::ColorF(0.25f, 0.6f, 1.0f, 1));
            v.rt->FillRectangle({cx, ly - 13 * d, cx + 2 * d, ly + 13 * d}, v.pen);
        }
        if (!risultati.empty()) {
            v.pen->SetColor(v.scuro ? D2D1::ColorF(1, 1, 1, 0.10f) : D2D1::ColorF(0, 0, 0, 0.08f));
            v.rt->FillRectangle({0, ALTO_BARRA * d, W, ALTO_BARRA * d + 1}, v.pen);
        }
        const float rr = std::max(8.0f, raggio::vetro() - 10.0f) * d;
        for (int i = 0; i < (int)risultati.size(); i++) {
            const Risultato& r = risultati[i];
            const float y0 = (ALTO_BARRA + 10 + i * ALTO_RIGA) * d;
            const D2D1_RECT_F riga = {8 * d, y0, W - 8 * d, y0 + ALTO_RIGA * d};
            const bool s = i == sel;
            if (s) {
                v.pen->SetColor(D2D1::ColorF(0.04f, 0.52f, 1.0f, 1));
                v.rt->FillRoundedRectangle({riga, std::min(rr, ALTO_RIGA * d / 2), std::min(rr, ALTO_RIGA * d / 2)}, v.pen);
            }
            const D2D1_COLOR_F c = s ? D2D1::ColorF(1, 1, 1, 1) : ink, c2 = s ? D2D1::ColorF(1, 1, 1, 0.75f) : tenue;
            // icona
            const float ix = riga.left + 12 * d, iy = y0 + (ALTO_RIGA - 30) * d / 2, il = 30 * d;
            auto it = icone.find(r.icona);
            if (!r.icona.empty() && it != icone.end() && it->second) v.rt->DrawBitmap(it->second, {ix, iy, ix + il, iy + il});
            else simbolo(r.tipo, ix + il / 2, iy + il / 2, c);
            const float tx = ix + il + 12 * d;
            v.testo(r.titolo, fTitolo, {tx, y0 + 5 * d, riga.right - 12 * d, y0 + 26 * d}, c);
            v.testo(r.sotto, fSotto, {tx, y0 + 25 * d, riga.right - 12 * d, y0 + 43 * d}, c2);
        }
        v.finisci();
    }

    void simbolo(Tipo t, float cx, float cy, D2D1_COLOR_F c) {
        const float d = v.dpi;
        v.pen->SetColor({c.r, c.g, c.b, c.a * 0.85f});
        switch (t) {
            case T_CALCOLO:
                v.rt->DrawRoundedRectangle({{cx - 9 * d, cy - 11 * d, cx + 9 * d, cy + 11 * d}, 3 * d, 3 * d}, v.pen, 1.6f * d);
                v.rt->DrawLine({cx - 5 * d, cy - 5 * d}, {cx + 5 * d, cy - 5 * d}, v.pen, 1.6f * d);
                for (int i = 0; i < 2; i++) for (int j = 0; j < 3; j++) v.rt->FillEllipse({{cx - 4.5f * d + j * 4.5f * d, cy + 1 * d + i * 5 * d}, 1.2f * d, 1.2f * d}, v.pen);
                break;
            case T_WEB:
                v.rt->DrawEllipse({{cx, cy}, 10 * d, 10 * d}, v.pen, 1.6f * d);
                v.rt->DrawEllipse({{cx, cy}, 4.5f * d, 10 * d}, v.pen, 1.4f * d);
                v.rt->DrawLine({cx - 10 * d, cy}, {cx + 10 * d, cy}, v.pen, 1.4f * d);
                break;
            case T_IMPOSTAZIONE:
                v.rt->DrawEllipse({{cx, cy}, 6 * d, 6 * d}, v.pen, 2.2f * d);
                for (int i = 0; i < 8; i++) {
                    const float a = i * 3.14159265f / 4 + 0.39f, co = std::cos(a), si = std::sin(a);
                    v.rt->DrawLine({cx + co * 7 * d, cy + si * 7 * d}, {cx + co * 9.5f * d, cy + si * 9.5f * d}, v.pen, 2.6f * d);
                }
                break;
            default:   // file o app senza icona
                v.rt->DrawRoundedRectangle({{cx - 8 * d, cy - 11 * d, cx + 8 * d, cy + 11 * d}, 2.5f * d, 2.5f * d}, v.pen, 1.6f * d);
        }
    }

    // pagine delle impostazioni: nome in italiano e in inglese, parole chiave nelle due lingue (si trova in tutte e due)
    static const std::vector<Risultato>& pagine() {
        static const wchar_t* t[][4] = {
                {L"Schermo", L"Display", L"display risoluzione monitor scala resolution scale", L"ms-settings:display"},
                {L"Audio", L"Sound", L"suono volume microfono altoparlanti audio microphone speakers", L"ms-settings:sound"},
                {L"Notifiche", L"Notifications", L"avvisi non disturbare alerts do not disturb", L"ms-settings:notifications"},
                {L"Bluetooth e dispositivi", L"Bluetooth & devices", L"cuffie mouse tastiera headphones keyboard", L"ms-settings:bluetooth"},
                {L"Wi-Fi", L"Wi-Fi", L"wireless rete internet network", L"ms-settings:network-wifi"},
                {L"Rete e Internet", L"Network & internet", L"ethernet connessione proxy vpn connection", L"ms-settings:network-status"},
                {L"Personalizzazione", L"Personalization", L"aspetto appearance", L"ms-settings:personalization"},
                {L"Sfondo", L"Background", L"wallpaper desktop sfondo", L"ms-settings:personalization-background"},
                {L"Colori e tema scuro", L"Colors and dark mode", L"modalità scura chiara colore dark light theme", L"ms-settings:colors"},
                {L"App installate", L"Installed apps", L"disinstalla programmi uninstall programs", L"ms-settings:appsfeatures"},
                {L"App predefinite", L"Default apps", L"browser apri con open with", L"ms-settings:defaultapps"},
                {L"App all'avvio", L"Startup apps", L"esecuzione automatica autostart", L"ms-settings:startupapps"},
                {L"Account", L"Accounts", L"utente profilo user profile", L"ms-settings:yourinfo"},
                {L"Data e ora", L"Date & time", L"orologio fuso orario clock time zone", L"ms-settings:dateandtime"},
                {L"Lingua e area geografica", L"Language & region", L"italiano inglese formato english format", L"ms-settings:regionlanguage"},
                {L"Tastiera e digitazione", L"Keyboard & typing", L"layout tastiera keyboard", L"ms-settings:typing"},
                {L"Mouse", L"Mouse", L"puntatore velocità touchpad pointer speed", L"ms-settings:mousetouchpad"},
                {L"Energia", L"Power", L"batteria sospensione spegnimento battery sleep", L"ms-settings:powersleep"},
                {L"Archiviazione", L"Storage", L"spazio disco pulizia disk space cleanup", L"ms-settings:storagesense"},
                {L"Windows Update", L"Windows Update", L"aggiornamenti updates", L"ms-settings:windowsupdate"},
                {L"Sicurezza di Windows", L"Windows Security", L"antivirus defender firewall", L"windowsdefender:"},
                {L"Privacy e sicurezza", L"Privacy & security", L"autorizzazioni fotocamera posizione permissions camera location", L"ms-settings:privacy"},
                {L"Stampanti e scanner", L"Printers & scanners", L"stampa print", L"ms-settings:printers"},
                {L"Informazioni sul sistema", L"About", L"pc specifiche nome versione specs name version", L"ms-settings:about"},
                {L"Gioco", L"Gaming", L"game bar modalità gioco game mode", L"ms-settings:gaming-gamebar"},
                {L"Accessibilità", L"Accessibility", L"testo grande contrasto narratore large text contrast narrator", L"ms-settings:easeofaccess"},
                {L"Pannello di controllo", L"Control Panel", L"classico classic", L"control"},
                {L"Gestione attività", L"Task Manager", L"processi task manager processes", L"taskmgr"},
                {L"Impostazioni di FluidWin", L"FluidWin settings", L"dock gelatina genio panoramica jelly genie overview", L"*fluidwin"},
        };
        static std::vector<Risultato> p[testi::N_LINGUE];
        std::vector<Risultato>& v = p[testi::attuale()];
        if (v.empty()) for (auto& x : t) v.push_back({T_IMPOSTAZIONE, testi::t(x[0], x[1]), x[2], x[3], L""});
        return v;
    }

    // ---- thread: file dall'indice di ricerca di Windows e icone ----
    static DWORD WINAPI lavoratore(LPVOID p) {
        Ricerca* r = (Ricerca*)p;
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        for (;;) {
            WaitForSingleObject(r->evento, INFINITE);
            for (;;) {
                std::wstring q, ic; LONG g = -1;
                EnterCriticalSection(&r->cs);
                if (r->genRichiesta >= 0) { q = r->richiesta; g = r->genRichiesta; r->genRichiesta = -1; }
                else if (!r->iconeDaFare.empty()) { ic = r->iconeDaFare.front(); r->iconeDaFare.pop_front(); r->iconeInCorso++; }
                LeaveCriticalSection(&r->cs);
                if (g >= 0) {
                    // al massimo 8 (prima 5), dopo aver saltato quelli di sistema; quanti se ne vedono lo decide componi
                    auto* lista = new std::vector<Risultato>(cercaFile(q, 8));
                    if (g != r->generazione || !consegna::posta(r->v.fin, WM_APP + 1, (WPARAM)g, lista)) delete lista;
                } else if (!ic.empty()) {
                    Pixel px; px.chiave = ic;
                    pixelIcona(ic, 64, px.w, px.h, px.px);
                    EnterCriticalSection(&r->cs); r->iconePronte.push_back(std::move(px)); r->iconeInCorso--; LeaveCriticalSection(&r->cs);
                } else break;
            }
        }
        return 0;
    }

    // file e cartelle dall'indice di Windows (indice.h, condiviso con il launcher): tutti i luoghi indicizzati, senza
    // AppData, cartelle nascoste e menu Start. Prima solo la cartella dell'utente
    static std::vector<Risultato> cercaFile(const std::wstring& q, int quanti) {
        std::vector<Risultato> out;
        for (auto& f : indice::cerca(q, quanti, true)) out.push_back({T_FILE, f.nome, f.cartella, f.percorso, f.percorso});
        return out;
    }

    // pixel dell'icona (premoltiplicati) dalla shell
    static bool pixelIcona(const std::wstring& percorso, int lato, int& w, int& h, std::vector<UINT>& px) {
        IShellItemImageFactory* fab = nullptr;
        if (FAILED(SHCreateItemFromParsingName(percorso.c_str(), nullptr, IID_PPV_ARGS(&fab)))) return false;
        HBITMAP hb = nullptr;
        const HRESULT hr = fab->GetImage({lato, lato}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hb);
        fab->Release();
        if (FAILED(hr) || !hb) {
            // alcuni comandi (URI di Steam/Epic, AppUserModelID non risolvibili) non hanno un'immagine shell:
            // quando il chiamante conosce l'exe vero arriva qui il percorso normale, quindi tentiamo l'icona Win32.
            SHFILEINFOW fi{};
            HICON icon = SHGetFileInfoW(percorso.c_str(), 0, &fi, sizeof(fi), SHGFI_ICON | SHGFI_LARGEICON) ? fi.hIcon : nullptr;
            if (!icon) return false;
            HDC scr = GetDC(nullptr), mem = CreateCompatibleDC(scr);
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof(BITMAPINFOHEADER), 64, -64, 1, 32, BI_RGB};
            void* bits = nullptr;
            HBITMAP dib = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (dib && mem && bits) {
                HGDIOBJ vecchio = SelectObject(mem, dib);
                DrawIconEx(mem, 0, 0, icon, 64, 64, 0, nullptr, DI_NORMAL);
                GdiFlush();
                w = h = 64;
                px.assign((const UINT*)bits, (const UINT*)bits + (size_t)w * h);
                SelectObject(mem, vecchio);
                DeleteObject(dib);
                DeleteDC(mem);
                ReleaseDC(nullptr, scr);
                DestroyIcon(icon);
                bool alfa = false;
                for (UINT p : px) if (p >> 24) { alfa = true; break; }
                for (UINT& p : px) {
                    const UINT a = alfa ? (p >> 24) : 255;
                    p = (a << 24) | ((((p >> 16) & 255) * a / 255) << 16) | ((((p >> 8) & 255) * a / 255) << 8) | ((p & 255) * a / 255);
                }
                return true;
            }
            if (dib) DeleteObject(dib);
            if (mem) DeleteDC(mem);
            ReleaseDC(nullptr, scr);
            DestroyIcon(icon);
            return false;
        }
        BITMAP bm{}; GetObject(hb, sizeof(bm), &bm);
        w = bm.bmWidth; h = bm.bmHeight;
        px.assign((size_t)w * h, 0);
        BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
        HDC scr = GetDC(nullptr); GetDIBits(scr, hb, 0, h, px.data(), &bi, DIB_RGB_COLORS); ReleaseDC(nullptr, scr);
        DeleteObject(hb);
        bool alfa = false;
        for (UINT p : px) if (p >> 24) { alfa = true; break; }
        for (UINT& p : px) {
            const UINT a = alfa ? (p >> 24) : 255;
            p = (a << 24) | ((((p >> 16) & 255) * a / 255) << 16) | ((((p >> 8) & 255) * a / 255) << 8) | ((p & 255) * a / 255);
        }
        return true;
    }
};

}  // namespace ricerca
