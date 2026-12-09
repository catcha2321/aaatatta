// Friendzone's tools for working on co-op without rebuilding for every change.
//
// tune: Kerosene\coop_tune.ini, reread whenever it changes (checked every second). Code asks for a value with
//   tune::get("key", default); every key asked for is written into the file with its default, so the file always
//   lists what can be tuned. Edit a number, save: it takes effect within a second, in game.
// record: L3 + R3 together (or Pause) in game, or a file named record.now in Kerosene\ (deleted when seen), saves a screenshot of the
//   game window and three seconds of co-op state (one line per script tick) into Kerosene\records\.

#include "kerosene.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wincodec.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace tune {
namespace {
std::mutex g_lock;
std::map<std::string, float> g_values;    // from the file
std::map<std::string, float> g_defaults;  // every key asked for
FILETIME g_stamp{};
double g_checkAt = 0;
bool g_dirty = false;  // keys asked for that the file doesn't list yet

std::wstring path() { return util::dataDir() + L"coop_tune.ini"; }

void read() {
    std::map<std::string, float> v;
    if (FILE* f = _wfsopen(path().c_str(), L"r", _SH_DENYNO)) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            std::string l = line;
            const size_t hash = l.find_first_of(";#");
            if (hash != std::string::npos) l.resize(hash);
            const size_t eq = l.find('=');
            if (eq == std::string::npos) continue;
            std::string k = l.substr(0, eq), val = l.substr(eq + 1);
            auto trim = [](std::string& s) {
                while (!s.empty() && isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
                size_t i = 0;
                while (i < s.size() && isspace(static_cast<unsigned char>(s[i]))) ++i;
                s.erase(0, i);
            };
            trim(k);
            trim(val);
            if (k.empty() || val.empty()) continue;
            char* end = nullptr;
            const float x = std::strtof(val.c_str(), &end);
            if (end != val.c_str()) v[k] = x;
        }
        fclose(f);
    }
    std::lock_guard<std::mutex> lock(g_lock);
    g_values.swap(v);
    for (auto& d : g_defaults)
        if (!g_values.count(d.first)) g_dirty = true;
}

// Adds the keys the file doesn't list yet, with their defaults.
void addMissing() {
    std::vector<std::pair<std::string, float>> add;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        for (auto& d : g_defaults)
            if (!g_values.count(d.first)) add.push_back(d);
        g_dirty = false;
    }
    if (add.empty()) return;
    const bool fresh = GetFileAttributesW(path().c_str()) == INVALID_FILE_ATTRIBUTES;
    if (FILE* f = _wfopen(path().c_str(), L"a")) {
        if (fresh)
            fputs("; Friendzone co-op tuning: change a number and save, it takes effect in game within a second.\n"
                  "; A key that's removed goes back to its default (and is written here again).\n",
                  f);
        for (auto& a : add) fprintf(f, "%s = %g\n", a.first.c_str(), a.second);
        fclose(f);
    }
    read();
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(path().c_str(), GetFileExInfoStandard, &a)) g_stamp = a.ftLastWriteTime;
}
}  // namespace

float get(const char* key, float def) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto d = g_defaults.find(key);
    if (d == g_defaults.end()) {
        g_defaults[key] = def;
        g_dirty = true;
    }
    auto v = g_values.find(key);
    return v != g_values.end() ? v->second : def;
}

void tick(double now) {
    if (now < g_checkAt) return;
    g_checkAt = now + 1.0;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(path().c_str(), GetFileExInfoStandard, &a)) {
        if (CompareFileTime(&a.ftLastWriteTime, &g_stamp) != 0) {
            g_stamp = a.ftLastWriteTime;
            read();
            util::log("tune: coop_tune.ini read (%zu values)", g_values.size());
        }
    }
    if (g_dirty) addMissing();
}
}  // namespace tune

namespace shot {
namespace {
// The game's main window: the biggest visible top-level window of this process.
HWND gameWindow() {
    struct Find { DWORD pid; HWND best; LONG area; } f{GetCurrentProcessId(), nullptr, 0};
    EnumWindows(
        [](HWND h, LPARAM p) -> BOOL {
            auto* f = reinterpret_cast<Find*>(p);
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid != f->pid || !IsWindowVisible(h)) return TRUE;
            wchar_t cls[64] = {};
            GetClassNameW(h, cls, 64);
            if (wcscmp(cls, L"ViceHookOverlay") == 0) return TRUE;
            RECT r;
            GetClientRect(h, &r);
            const LONG area = r.right * r.bottom;
            if (area > f->area) { f->area = area; f->best = h; }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&f));
    return f.best;
}

bool saveJpeg(const std::wstring& file, const uint8_t* bgra, UINT w, UINT h, UINT pitch) {
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
    bool ok = false;
    IWICBitmap* bmp = nullptr;
    IWICBitmapScaler* half = nullptr;
    IWICFormatConverter* bgr = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    IPropertyBag2* props = nullptr;
    do {
        if (FAILED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGRA, pitch, pitch * h,
                                               const_cast<BYTE*>(bgra), &bmp)))
            break;
        if (FAILED(wic->CreateBitmapScaler(&half)) ||
            FAILED(half->Initialize(bmp, w / 2, h / 2, WICBitmapInterpolationModeFant)))
            break;
        if (FAILED(wic->CreateFormatConverter(&bgr)) ||
            FAILED(bgr->Initialize(half, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0,
                                   WICBitmapPaletteTypeCustom)))
            break;
        if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE))) break;
        if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) ||
            FAILED(enc->Initialize(stream, WICBitmapEncoderNoCache)))
            break;
        if (FAILED(enc->CreateNewFrame(&frame, &props)) || FAILED(frame->Initialize(props))) break;
        UINT fw = w / 2, fh = h / 2;
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        if (FAILED(frame->SetSize(fw, fh)) || FAILED(frame->SetPixelFormat(&fmt))) break;
        if (FAILED(frame->WriteSource(bgr, nullptr)) || FAILED(frame->Commit()) || FAILED(enc->Commit())) break;
        ok = true;
    } while (false);
    for (IUnknown* u : std::initializer_list<IUnknown*>{props, frame, enc, stream, bgr, half, bmp, wic})
        if (u) u->Release();
    return ok;
}

// The desktop as the screen shows it (DXGI desktop duplication: it sees the game's flip-model swap chain, which a
// GDI copy of the screen can miss), cropped to the game window, at half size.
bool capture(const std::wstring& file) {
    HWND game = gameWindow();
    if (!game) return false;
    RECT cr;
    GetClientRect(game, &cr);
    POINT org{0, 0};
    ClientToScreen(game, &org);
    HMONITOR mon = MonitorFromWindow(game, MONITOR_DEFAULTTONEAREST);

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx)))
        return false;
    bool ok = false;
    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIOutputDuplication* dup = nullptr;
    ID3D11Texture2D* staging = nullptr;
    do {
        if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgiDev))) || FAILED(dxgiDev->GetAdapter(&adapter))) break;
        IDXGIOutput* out = nullptr;
        DXGI_OUTPUT_DESC od{};
        for (UINT i = 0; adapter->EnumOutputs(i, &out) != DXGI_ERROR_NOT_FOUND; ++i) {
            out->GetDesc(&od);
            if (od.Monitor == mon) break;
            out->Release();
            out = nullptr;
        }
        if (!out) break;
        IDXGIOutput1* out1 = nullptr;
        const HRESULT q = out->QueryInterface(IID_PPV_ARGS(&out1));
        out->Release();
        if (FAILED(q)) break;
        const HRESULT d = out1->DuplicateOutput(dev, &dup);
        out1->Release();
        if (FAILED(d)) break;
        IDXGIResource* res = nullptr;
        DXGI_OUTDUPL_FRAME_INFO info{};
        HRESULT got = E_FAIL;
        for (int tries = 0; tries < 10; ++tries) {
            got = dup->AcquireNextFrame(200, &info, &res);
            if (SUCCEEDED(got) && info.LastPresentTime.QuadPart != 0) break;
            if (SUCCEEDED(got)) { res->Release(); res = nullptr; dup->ReleaseFrame(); }
        }
        if (FAILED(got) || !res) break;
        ID3D11Texture2D* tex = nullptr;
        res->QueryInterface(IID_PPV_ARGS(&tex));
        res->Release();
        if (!tex) { dup->ReleaseFrame(); break; }
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &staging))) ctx->CopyResource(staging, tex);
        tex->Release();
        dup->ReleaseFrame();
        if (!staging) break;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) break;
        const LONG x0 = (std::max<LONG>)(0, org.x - od.DesktopCoordinates.left);
        const LONG y0 = (std::max<LONG>)(0, org.y - od.DesktopCoordinates.top);
        const UINT w = UINT((std::min<LONG>)(cr.right, LONG(td.Width) - x0));
        const UINT h = UINT((std::min<LONG>)(cr.bottom, LONG(td.Height) - y0));
        if (w > 16 && h > 16)
            ok = saveJpeg(file, static_cast<const uint8_t*>(m.pData) + size_t(y0) * m.RowPitch + size_t(x0) * 4, w, h,
                          m.RowPitch);
        ctx->Unmap(staging, 0);
    } while (false);
    for (IUnknown* u : std::initializer_list<IUnknown*>{staging, dup, adapter, dxgiDev, ctx, dev})
        if (u) u->Release();
    return ok;
}
}  // namespace

void take(const std::wstring& file) {
    std::thread([file] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool ok = capture(file);
        util::log("record: screenshot %s", ok ? "saved" : "failed (no desktop duplication on this screen?)");
        CoUninitialize();
    }).detach();
}
}  // namespace shot

namespace record {
namespace {
FILE* g_file = nullptr;
double g_until = 0;
bool g_keyWas = false;
std::wstring g_name;

std::wstring stamp() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[64];
    swprintf(b, 64, L"%04d%02d%02d-%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}
}  // namespace

bool active() { return g_file != nullptr; }

// Script tick timing: how long co-op's part took, and the time since the last tick (the game's frame time, as the
// script sees it: a long gap is a hitch).
void perf(double now, double coopMs) {
    static double last = 0;
    const double gap = last > 0 ? (now - last) * 1000.0 : 0;
    last = now;
    if (g_file) fprintf(g_file, "perf t=%.3f coopMs=%.2f gapMs=%.1f\n", now, coopMs, gap);
    if (coopMs > tune::get("perf_log_ms", 8.f)) {
        static double logAt = 0;
        if (now - logAt > 2.0) { logAt = now; util::log("perf: co-op's tick took %.1f ms", coopMs); }
    }
}

void line(const std::string& s) {
    if (g_file) fprintf(g_file, "%s\n", s.c_str());
}

void start(const char* why) {
    if (g_file) return;
    const std::wstring dir = util::dataDir() + L"records\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    g_name = L"rec-" + stamp();
    g_file = _wfopen((dir + g_name + L".txt").c_str(), L"w");
    if (!g_file) return;
    g_until = util::now() + tune::get("record_seconds", 3.f);
    fprintf(g_file, "# Friendzone co-op record (%s), one line per script tick\n", why);
    shot::take(dir + g_name + L".jpg");
    util::toast("Recording co-op for %d s", int(tune::get("record_seconds", 3.f)));
    util::log("record: started (%s)", why);
}

void tick(double now) {
    // Both sticks clicked in together on a controller (L3 + R3), or Pause on the keyboard. (F11 is noclip's key.)
    util::Pad pad{};
    const bool sticks = util::padState(&pad) && (pad.buttons & 0x00C0) == 0x00C0;
    const bool key = sticks || ui::keyDown(VK_PAUSE);
    if (key && !g_keyWas && !ui::isOpen()) start(sticks ? "L3+R3" : "Pause");
    g_keyWas = key;
    static double fileAt = 0;
    if (now > fileAt) {
        fileAt = now + 0.5;
        const std::wstring trig = util::dataDir() + L"record.now";
        if (GetFileAttributesW(trig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(trig.c_str());
            start("record.now");
        }
    }
    if (g_file && now > g_until) {
        fclose(g_file);
        g_file = nullptr;
        util::log("record: saved records\\%s.txt", util::toUtf8(g_name).c_str());
    }
}
}  // namespace record

namespace devtools {
void tick(double now) {
    tune::tick(now);
    record::tick(now);
}
}  // namespace devtools
