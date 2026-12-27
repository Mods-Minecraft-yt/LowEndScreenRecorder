// LiteRec: DXGI Desktop Duplication -> D3D11 video processor (NV12) -> hardware H.264 (Media Foundation)
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <complex>
#include <cstring>
#include <memory>
#include <uxtheme.h>
#include <cmath>
#include <deque>
#include <mutex>
#include <map>
#include <string>
#include <thread>
#include <vector>
#pragma comment(lib,"d3d11")
#pragma comment(lib,"d3dcompiler")
#pragma comment(lib,"dxgi")
#pragma comment(lib,"mf")
#pragma comment(lib,"mfplat")
#pragma comment(lib,"mfreadwrite")
#pragma comment(lib,"mfuuid")
#pragma comment(lib,"strmiids")
#pragma comment(lib,"ole32")
#pragma comment(lib,"user32")
#pragma comment(lib,"gdi32")
#pragma comment(lib,"shell32")
#pragma comment(lib,"dwmapi")
#pragma comment(lib,"uxtheme")
#pragma comment(lib,"uuid")
using Microsoft::WRL::ComPtr;

struct Cfg { int monitor, fps, mbps, height, audio; std::wstring dir, mic; bool denoise, separate; };
static HWND lMic, cMic, kClean, kSep;
static std::vector<std::wstring> micIds;
static HWND win, cMon, cFps, cRate, cRes, cAud, bRec, bStop, bDir, sDir, sStat;
static std::atomic<bool> stopFlag, running;
static std::thread worker;
static std::wstring folder;
#define WM_STAT (WM_APP+1)
#define WM_DONE (WM_APP+2)

static void Check(HRESULT hr, const wchar_t* what) {
    if (FAILED(hr)) { wchar_t b[300]; swprintf_s(b, L"%s failed (0x%08X)", what, (unsigned)hr); throw std::wstring(b); }
}
#define OK(x) Check((x), L#x)
static void Post(UINT m, const std::wstring& s) { PostMessageW(win, m, 0, (LPARAM)new std::wstring(s)); }

//DSP-BEGIN
struct Biquad { // peaking EQ
    float b0, b1, b2, a1, a2, z1 = 0, z2 = 0;
    Biquad(float hz, float q, float db) {
        float A = std::pow(10.0f, db / 40), w = 6.2831853f * hz / 48000, al = std::sin(w) / (2 * q), a0 = 1 + al / A;
        b0 = (1 + al * A) / a0; b1 = -2 * std::cos(w) / a0; b2 = (1 - al * A) / a0; a1 = b1; a2 = (1 - al / A) / a0;
    }
    float Process(float x) { float y = b0 * x + z1; z1 = b1 * x - a1 * y + z2; z2 = b2 * x - a2 * y; return y; }
};

struct Voice { // EQ, auto level, gentle expander, compressor, limiter
    Biquad warmth{ 140, 0.9f, 3 }, mud{ 320, 1.0f, -4 }, presence{ 3500, 0.9f, 4 }, air{ 10000, 0.7f, 3 };
    float sLow = 0, sEnv = 0;
    float env = 0, floor = 1e-6f, level = 3e-4f, gain = 8, gate = 1, comp = 0, peak = 0;
    int hold = 0;
    float Process(float x) {
        x = air.Process(presence.Process(mud.Process(warmth.Process(x))));
        // de-esser: turn down harsh "s" sounds only
        sLow += 0.48f * (x - sLow); float hiss = x - sLow;
        sEnv += (std::fabs(hiss) - sEnv) * 0.01f;
        if (sEnv * sEnv > env * 0.25f) x -= hiss * 0.5f;
        float p = x * x;
        env += (p - env) * (p > env ? 0.004f : 0.0004f);
        floor = std::fmax(std::fmin(floor * 1.000005f, env > 1e-9f ? env : floor), 1e-9f);
        if (env > floor * 8 && env > 1e-9f) { hold = 19200; level += (env - level) * 0.00005f; } // talking; hold 0.4 s
        else if (hold > 0) hold--;
        float want = std::fmin(std::fmax(0.2f / std::sqrt(level + 1e-12f), 1.0f), 200.0f); // up to +46 dB
        gain += (want - gain) * (want < gain ? 0.0005f : 0.00008f);
        float open = hold ? 1.0f : 0.15f;
        gate += (open - gate) * (open > gate ? 0.01f : 0.0002f);
        float y = x * gain * gate, m = std::fabs(y);
        comp += (m - comp) * (m > comp ? 0.01f : 0.0002f);
        if (comp > 0.25f) y *= std::pow(0.25f / comp, 0.6f);
        y *= 1.6f;
        peak = std::fmax(std::fabs(y), peak * 0.9997f);
        return peak > 0.89f ? y * (0.89f / peak) : y; // never clips
    }
};

struct Denoise { // spectral noise suppressor, 48 kHz mono, output delayed by N samples
    static const int N = 1024, H = 256, B = N / 2 + 1;
    float win[N], in[N] = {}, ola[N] = {}, out[H] = {}, S[B] = {}, noise[B] = {}, gain[B] = {}, last[B] = {};
    int pos = 0, frames = 0;
    Voice voice;
    Denoise() { for (int i = 0; i < N; i++) win[i] = std::sqrt(0.5f - 0.5f * std::cos(6.2831853f * i / N)); }
    static void Fft(std::complex<float>* a) {
        for (int i = 1, j = 0; i < N; i++) {
            int bit = N >> 1; for (; j & bit; bit >>= 1) j ^= bit; j ^= bit;
            if (i < j) std::swap(a[i], a[j]);
        }
        for (int len = 2; len <= N; len <<= 1) {
            std::complex<float> step = std::polar(1.0f, -6.2831853f / len);
            for (int i = 0; i < N; i += len) {
                std::complex<float> w = 1;
                for (int k = 0; k < len / 2; k++, w *= step) {
                    auto u = a[i + k], v = a[i + k + len / 2] * w;
                    a[i + k] = u + v; a[i + k + len / 2] = u - v;
                }
            }
        }
    }
    void Frame() {
        std::complex<float> a[N]; float energy = 0;
        for (int i = 0; i < N; i++) { a[i] = in[i] * win[i]; energy += in[i] * in[i]; }
        Fft(a);
        bool learn = energy > 1e-10f && ++frames > 3; // ignore digital silence and start-up
        for (int k = 0; k < B; k++) {
            float P = std::norm(a[k]);
            if (learn) {
                S[k] = frames == 4 ? P : 0.8f * S[k] + 0.2f * P;
                noise[k] = frames == 4 || S[k] < noise[k] ? S[k] : noise[k] * 1.002f;
            }
            float post = P / (3 * noise[k] + 1e-12f);
            float prio = 0.98f * gain[k] * gain[k] * last[k] + 0.02f * std::fmax(post - 1, 0.0f);
            gain[k] = prio / (1 + prio); last[k] = post;
            a[k] *= k < 2 ? 0 : std::fmax(gain[k], 0.07f); // up to about 23 dB cut; rumble removed
            if (k && k < N / 2) a[N - k] = std::conj(a[k]);
        }
        for (auto& v : a) v = std::conj(v);
        Fft(a);
        for (int i = 0; i < N; i++) ola[i] += a[i].real() / N * win[i] * 0.5f;
        std::memcpy(out, ola, sizeof(out));
        std::memmove(ola, ola + H, (N - H) * sizeof(float)); std::memset(ola + N - H, 0, sizeof(out));
        std::memmove(in, in + H, (N - H) * sizeof(float));
    }
    float Process(float x) {
        float y = out[pos]; in[N - H + pos] = x;
        if (++pos == H) { Frame(); pos = 0; }
        return voice.Process(y);
    }
};
//DSP-END

struct Wav { // 32-bit float stereo
    FILE* f = nullptr; DWORD bytes = 0;
    void Put(const void* p, size_t n) { fwrite(p, 1, n, f); }
    void Header() {
        DWORD riff = 36 + bytes, size = 16, rate = 48000, bps = 384000; WORD tag = 3, ch = 2, block = 8, bits = 32;
        Put("RIFF", 4); Put(&riff, 4); Put("WAVEfmt ", 8); Put(&size, 4); Put(&tag, 2); Put(&ch, 2);
        Put(&rate, 4); Put(&bps, 4); Put(&block, 2); Put(&bits, 2); Put("data", 4); Put(&bytes, 4);
    }
    void Open(const std::wstring& path) {
        if (_wfopen_s(&f, path.c_str(), L"wb")) throw std::wstring(L"Could not create " + path);
        Header();
    }
    void Write(const std::vector<float>& v) { if (f) { Put(v.data(), v.size() * 4); bytes += (DWORD)v.size() * 4; } }
    ~Wav() { if (f) { fseek(f, 0, SEEK_SET); Header(); fclose(f); } }
};

struct Audio {
    ComPtr<IAudioClient> client; ComPtr<IAudioCaptureClient> cap; std::vector<float> fifo; // starts at the next sample to be written
    double origin = 0; // recording start in 100 ns units
    bool mic = false; float inPeak = 0;
    std::unique_ptr<Denoise> dn; std::unique_ptr<Wav> raw, clean;
    void Open(bool loopback, const std::wstring& id) {
        ComPtr<IMMDeviceEnumerator> en; ComPtr<IMMDevice> dev;
        OK(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)));
        if (!loopback && !id.empty()) OK(en->GetDevice(id.c_str(), &dev));
        else OK(en->GetDefaultAudioEndpoint(loopback ? eRender : eCapture, eConsole, &dev));
        WAVEFORMATEX f{ WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 384000, 8, 32, 0 };
        DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        if (loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
        mic = !loopback;
        HRESULT hr = E_FAIL;
        for (int tryRaw = 0; tryRaw >= 0 && FAILED(hr); tryRaw--) { // normal mic path, so the driver's boost applies
            client.Reset();
            OK(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)client.GetAddressOf()));
            ComPtr<IAudioClient2> c2;
            if (tryRaw && SUCCEEDED(client.As(&c2))) {
                AudioClientProperties p{ sizeof(p), FALSE, AudioCategory_Other, AUDCLNT_STREAMOPTIONS_RAW };
                c2->SetClientProperties(&p);
            }
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 10000000, 0, &f, nullptr);
        }
        Check(hr, L"Opening audio device");
        OK(client->GetService(IID_PPV_ARGS(&cap)));
    }
    void Drain(long long done) {
        UINT32 n = 0;
        while (SUCCEEDED(cap->GetNextPacketSize(&n)) && n) {
            BYTE* p; DWORD fl; UINT64 qpc = 0;
            OK(cap->GetBuffer(&p, &n, &fl, nullptr, &qpc));
            long long skip = 0;
            if (!(fl & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)) {
                // place the packet by its capture time: pad gaps, cut overlaps
                long long gap = (long long)((qpc - origin) * 0.0048) - (done + (long long)fifo.size() / 2);
                if (gap > 480) fifo.insert(fifo.end(), (size_t)gap * 2, 0.0f);
                else if (gap < -480) skip = std::min((long long)n, -gap);
            }
            if (fl & AUDCLNT_BUFFERFLAGS_SILENT) fifo.insert(fifo.end(), (size_t)(n - skip) * 2, 0.0f);
            else fifo.insert(fifo.end(), (float*)p + skip * 2, (float*)p + n * 2);
            cap->ReleaseBuffer(n);
        }
    }
};

static void WriteAudio(IMFSinkWriter* w, DWORD stream, std::vector<Audio>& src, long long& done, long long target, long long least = 4800) {
    for (auto& a : src) a.Drain(done);
    long long n = target - done;
    if (n < least) return;
    std::vector<float> mix((size_t)n * 2, 0.0f);
    for (auto& a : src) {
        std::vector<float> x((size_t)n * 2, 0.0f);
        size_t have = std::min(a.fifo.size(), x.size());
        std::copy(a.fifo.begin(), a.fifo.begin() + have, x.begin());
        a.fifo.erase(a.fifo.begin(), a.fifo.begin() + have);
        if (a.mic) for (float v : x) a.inPeak = std::max(a.inPeak, std::fabs(v));
        if (a.raw) a.raw->Write(x);
        if (a.dn) for (size_t i = 0; i < x.size(); i += 2) x[i] = x[i + 1] = a.dn->Process(std::fabs(x[i]) > std::fabs(x[i + 1]) ? x[i] : x[i + 1]);
        if (a.clean) a.clean->Write(x);
        float vol = !a.mic && src.size() > 1 ? 0.35f : 1.0f; // keep game sound under the voice
        for (size_t i = 0; i < x.size(); i++) mix[i] += x[i] * vol;
    }
    ComPtr<IMFMediaBuffer> buf; ComPtr<IMFSample> s; BYTE* p;
    OK(MFCreateMemoryBuffer((DWORD)n * 4, &buf));
    OK(buf->Lock(&p, nullptr, nullptr));
    for (size_t i = 0; i < mix.size(); i++) ((short*)p)[i] = (short)(std::max(-1.0f, std::min(1.0f, mix[i])) * 32767);
    buf->Unlock(); buf->SetCurrentLength((DWORD)n * 4);
    OK(MFCreateSample(&s)); s->AddBuffer(buf.Get());
    s->SetSampleTime(done * 10000000 / 48000); s->SetSampleDuration(n * 10000000 / 48000);
    OK(w->WriteSample(stream, s.Get()));
    done = target;
}

static ComPtr<IMFMediaType> Type(REFGUID major, REFGUID sub) {
    ComPtr<IMFMediaType> t; OK(MFCreateMediaType(&t));
    t->SetGUID(MF_MT_MAJOR_TYPE, major); t->SetGUID(MF_MT_SUBTYPE, sub); return t;
}

struct Pointer {
    struct Shape { ComPtr<ID3D11ShaderResourceView> view; int w, h, hx, hy; };
    ID3D11Device* dev; ID3D11DeviceContext* ctx; RECT screen;
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11RenderTargetView> target;
    std::map<HCURSOR, Shape> shapes;
    void Init(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Texture2D* out, RECT r) {
        dev = d; ctx = c; screen = r;
        static const char code[] =
            "Texture2D t; SamplerState s; struct V { float4 p : SV_Position; float2 u : TEXCOORD; };"
            "V vs(uint i : SV_VertexID) { V o; o.u = float2(i & 1, i >> 1); o.p = float4(o.u.x * 2 - 1, 1 - o.u.y * 2, 0, 1); return o; }"
            "float4 ps(V i) : SV_Target { return t.Sample(s, i.u); }";
        ComPtr<ID3DBlob> v, p;
        OK(D3DCompile(code, sizeof(code) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &v, nullptr));
        OK(D3DCompile(code, sizeof(code) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &p, nullptr));
        OK(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs));
        OK(dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps));
        D3D11_BLEND_DESC b{};
        b.RenderTarget[0] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
                              D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
        OK(dev->CreateBlendState(&b, &blend));
        OK(dev->CreateRenderTargetView(out, nullptr, &target));
    }
    Shape Load(HCURSOR cursor) {
        Shape out{}; ICONINFO ii; BITMAP bm{};
        if (!GetIconInfo(cursor, &ii)) return out;
        GetObjectW(ii.hbmColor ? ii.hbmColor : ii.hbmMask, sizeof(bm), &bm);
        out.w = bm.bmWidth; out.h = ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2;
        out.hx = ii.xHotspot; out.hy = ii.yHotspot;
        DeleteObject(ii.hbmMask); if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (out.w <= 0 || out.h <= 0) return out;
        BITMAPINFO bi{}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), out.w, -out.h, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dib) { DeleteDC(dc); return out; }
        HGDIOBJ old = SelectObject(dc, dib);
        RECT all{ 0, 0, out.w, out.h };
        auto draw = [&](int brush) {
            FillRect(dc, &all, (HBRUSH)GetStockObject(brush));
            DrawIconEx(dc, 0, 0, cursor, out.w, out.h, 0, nullptr, DI_NORMAL);
            GdiFlush();
        };
        size_t n = (size_t)out.w * out.h * 4;
        draw(BLACK_BRUSH);
        std::vector<BYTE> px((BYTE*)bits, (BYTE*)bits + n);
        draw(WHITE_BRUSH);
        for (size_t i = 0; i < n; i += 4) // difference between the two gives transparency
            px[i + 3] = (BYTE)(255 - std::max(0, std::min(255, ((BYTE*)bits)[i + 1] - px[i + 1])));
        SelectObject(dc, old); DeleteObject(dib); DeleteDC(dc);
        D3D11_TEXTURE2D_DESC td{ (UINT)out.w, (UINT)out.h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
        D3D11_SUBRESOURCE_DATA data{ px.data(), (UINT)out.w * 4, 0 };
        ComPtr<ID3D11Texture2D> tex;
        if (SUCCEEDED(dev->CreateTexture2D(&td, &data, &tex))) dev->CreateShaderResourceView(tex.Get(), nullptr, &out.view);
        return out;
    }
    void Draw(const CURSORINFO& ci) {
        auto it = shapes.find(ci.hCursor);
        if (it == shapes.end()) it = shapes.emplace(ci.hCursor, Load(ci.hCursor)).first;
        const Shape& s = it->second;
        if (!s.view) return;
        D3D11_VIEWPORT vp{ float(ci.ptScreenPos.x - screen.left - s.hx), float(ci.ptScreenPos.y - screen.top - s.hy), float(s.w), float(s.h), 0, 1 };
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        ctx->OMSetBlendState(blend.Get(), nullptr, 0xffffffff);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 1, s.view.GetAddressOf());
        ctx->Draw(4, 0);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
};

static void Record(Cfg c) {
    // Hardware encoder must exist; never fall back to software.
    MFT_REGISTER_TYPE_INFO in{ MFMediaType_Video, MFVideoFormat_NV12 }, outInfo{ MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** acts = nullptr; UINT32 count = 0;
    OK(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &in, &outInfo, &acts, &count));
    for (UINT32 i = 0; i < count; i++) acts[i]->Release();
    CoTaskMemFree(acts);
    if (!count) throw std::wstring(L"No hardware H.264 encoder. Install the Intel HD Graphics 5500 driver (see README).");

    ComPtr<IDXGIFactory1> factory; ComPtr<IDXGIAdapter1> adapter; ComPtr<IDXGIOutput> output;
    OK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    OK(factory->EnumAdapters1(0, &adapter));
    OK(adapter->EnumOutputs(c.monitor, &output));
    ComPtr<IDXGIOutput1> output1; OK(output.As(&output1));
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    OK(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
    ComPtr<ID3D11Multithread> mt; OK(dev.As(&mt)); mt->SetMultithreadProtected(TRUE);
    ComPtr<IDXGIOutputDuplication> dup; OK(output1->DuplicateOutput(dev.Get(), &dup));
    DXGI_OUTDUPL_DESC dd; dup->GetDesc(&dd);
    UINT W = dd.ModeDesc.Width, H = dd.ModeDesc.Height;
    // screen is about as fast as the target (e.g. 60.06 Hz): keep every frame
    DXGI_RATIONAL hz = dd.ModeDesc.RefreshRate;
    bool every = hz.Denominator && hz.Numerator <= 1.02 * c.fps * hz.Denominator;
    std::atomic<long long> missed{0}, captured{0};
    UINT oh = c.height && (UINT)c.height < H ? c.height : H & ~1u;
    UINT ow = (UINT)((unsigned long long)W * oh / H) & ~1u;

    D3D11_TEXTURE2D_DESC td{ W, H, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
    ComPtr<ID3D11Texture2D> clean, comp;
    OK(dev->CreateTexture2D(&td, nullptr, &clean));
    OK(dev->CreateTexture2D(&td, nullptr, &comp));

    ComPtr<ID3D11VideoDevice> vdev; ComPtr<ID3D11VideoContext> vctx; OK(dev.As(&vdev)); OK(ctx.As(&vctx));
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{ D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {(UINT)c.fps,1}, W, H, {(UINT)c.fps,1}, ow, oh, D3D11_VIDEO_USAGE_OPTIMAL_SPEED };
    ComPtr<ID3D11VideoProcessorEnumerator> ve; ComPtr<ID3D11VideoProcessor> vp; ComPtr<ID3D11VideoProcessorInputView> iv;
    OK(vdev->CreateVideoProcessorEnumerator(&cd, &ve));
    OK(vdev->CreateVideoProcessor(ve.Get(), 0, &vp));
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{ 0, D3D11_VPIV_DIMENSION_TEXTURE2D };
    OK(vdev->CreateVideoProcessorInputView(comp.Get(), ve.Get(), &ivd, &iv));
    ComPtr<ID3D11VideoProcessorInputView> ivClean; // used when there is no cursor to draw
    OK(vdev->CreateVideoProcessorInputView(clean.Get(), ve.Get(), &ivd, &ivClean));
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{}; cs.YCbCr_Matrix = 1; cs.Nominal_Range = 1;
    vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &cs);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{}; // full-range RGB input
    vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &rgb);
    vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);

    SYSTEMTIME t; GetLocalTime(&t); wchar_t name[64];
    swprintf_s(name, L"\\LiteRec_%04d%02d%02d_%02d%02d%02d.mp4", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::wstring path = c.dir + name;

    UINT token; ComPtr<IMFDXGIDeviceManager> mgr;
    OK(MFCreateDXGIDeviceManager(&token, &mgr)); OK(mgr->ResetDevice(dev.Get(), token));
    ComPtr<IMFAttributes> wa; OK(MFCreateAttributes(&wa, 4));
    wa->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    wa->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE); // video queue is bounded by the allocator
    wa->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, mgr.Get());
    ComPtr<IMFSinkWriter> writer; OK(MFCreateSinkWriterFromURL(path.c_str(), nullptr, wa.Get(), &writer));

    auto vo = Type(MFMediaType_Video, MFVideoFormat_H264), vi = Type(MFMediaType_Video, MFVideoFormat_NV12);
    for (auto* m : { vo.Get(), vi.Get() }) {
        MFSetAttributeSize(m, MF_MT_FRAME_SIZE, ow, oh);
        MFSetAttributeRatio(m, MF_MT_FRAME_RATE, c.fps, 1);
        m->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        m->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        m->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        m->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        m->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    }
    vo->SetUINT32(MF_MT_AVG_BITRATE, c.mbps * 1000000);
    DWORD vs, as = 0;
    OK(writer->AddStream(vo.Get(), &vs));
    ComPtr<IMFAttributes> ep; OK(MFCreateAttributes(&ep, 3));
    ep->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
    ep->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, c.mbps * 1000000);
    ep->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, 0); // fastest
    ep->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    OK(writer->SetInputMediaType(vs, vi.Get(), ep.Get()));

    ComPtr<IMFSinkWriterEx> ex; OK(writer.As(&ex));
    bool hardware = false;
    for (DWORD i = 0;; i++) {
        GUID cat; ComPtr<IMFTransform> mft; ComPtr<IMFAttributes> a; UINT32 len = 0;
        if (FAILED(ex->GetTransformForStream(vs, i, &cat, &mft))) break;
        if (cat == MFT_CATEGORY_VIDEO_ENCODER && SUCCEEDED(mft->GetAttributes(&a)) && SUCCEEDED(a->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &len))) hardware = true;
    }
    if (!hardware) throw std::wstring(L"Windows chose a software encoder; stopped. Update the Intel driver or lower resolution/FPS.");

    std::vector<Audio> src;
    if (c.audio & 1) { src.emplace_back(); src.back().Open(true, L""); }
    if (c.audio & 2) { src.emplace_back(); src.back().Open(false, c.mic);
        Audio& m = src.back();
        if (c.separate) {
            std::wstring base = path.substr(0, path.size() - 4);
            m.raw.reset(new Wav); m.raw->Open(base + L"_mic_raw.wav");
            if (c.denoise) { m.clean.reset(new Wav); m.clean->Open(base + L"_mic_clean.wav"); }
        }
        if (c.denoise) { m.dn.reset(new Denoise); if (m.raw) m.raw->Write(std::vector<float>(Denoise::N * 2, 0.0f)); }
    }
    if (!src.empty()) {
        auto ao = Type(MFMediaType_Audio, MFAudioFormat_AAC), ai = Type(MFMediaType_Audio, MFAudioFormat_PCM);
        for (auto* m : { ao.Get(), ai.Get() }) {
            m->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            m->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            m->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        }
        ao->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000); // 192 kbps
        ai->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        ai->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 192000);
        OK(writer->AddStream(ao.Get(), &as));
        OK(writer->SetInputMediaType(as, ai.Get(), nullptr));
    }

    ComPtr<IMFVideoSampleAllocatorEx> pool; OK(MFCreateVideoSampleAllocatorEx(IID_PPV_ARGS(&pool)));
    OK(pool->SetDirectXManager(mgr.Get()));
    ComPtr<IMFAttributes> pa; OK(MFCreateAttributes(&pa, 1));
    pa->SetUINT32(MF_SA_D3D11_BINDFLAGS, D3D11_BIND_RENDER_TARGET);
    OK(pool->InitializeSampleAllocatorEx(4, 8, pa.Get(), vi.Get()));

    std::map<ID3D11Texture2D*, ComPtr<ID3D11VideoProcessorOutputView>> views;
    OK(writer->BeginWriting());
    for (auto& a : src) OK(a.client->Start());
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER freq, start, now; QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&start);
    long long audioDone = 0, written = 0, dropped = 0, lastCap = 0, lastWr = 0, lastCpu = 0;
    double lastStat = 0, elapsed = 0, lastPts = -1;
    SYSTEM_INFO si; GetSystemInfo(&si);

    for (auto& a : src) a.origin = start.QuadPart * (1e7 / freq.QuadPart) + (a.dn ? Denoise::N * 1e7 / 48000 : 0);
    ComPtr<ID3D11Texture2D> ring[8];
    D3D11_TEXTURE2D_DESC rd; clean->GetDesc(&rd);
    for (auto& r : ring) OK(dev->CreateTexture2D(&rd, nullptr, &r));
    std::mutex mx; std::deque<std::pair<int, double>> ready; std::vector<int> spare{ 0,1,2,3,4,5,6,7 };
    int cur = -1;
    std::atomic<bool> quit{ false }, changed{ false };
    struct Joiner { std::atomic<bool>& q; std::thread t; ~Joiner() { q = true; if (t.joinable()) t.join(); } };
    Joiner grab{ quit, std::thread([&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        HANDLE tick = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        double period = hz.Numerator ? double(hz.Denominator) / hz.Numerator : 1.0 / c.fps;
        double step = 1.0 / c.fps, nextAt = 0, sent = -1, lastPresent = 0;
        while (!quit) {
            if (!dup) output1->DuplicateOutput(dev.Get(), &dup);
            DXGI_OUTDUPL_FRAME_INFO fi; ComPtr<IDXGIResource> res;
            HRESULT hr = dup ? dup->AcquireNextFrame(0, &fi, &res) : DXGI_ERROR_WAIT_TIMEOUT;
            if (FAILED(hr)) {
                if (hr != DXGI_ERROR_WAIT_TIMEOUT) dup.Reset(); // fullscreen switch: reopen
                LARGE_INTEGER nap; nap.QuadPart = -20000;
                if (tick && SetWaitableTimer(tick, &nap, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(tick, INFINITE);
                else Sleep(2);
                continue;
            }
            double p = -1;
            if (fi.LastPresentTime.QuadPart) {
                ComPtr<ID3D11Texture2D> tex; res.As(&tex);
                D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
                if (d.Width != W || d.Height != H) { changed = true; dup->ReleaseFrame(); break; }
                if (captured && fi.AccumulatedFrames > 1) missed += fi.AccumulatedFrames - 1;
                ctx->CopyResource(clean.Get(), tex.Get()); captured++;
                double t = std::max(0.0, double(fi.LastPresentTime.QuadPart - start.QuadPart) / freq.QuadPart);
                if (every || t >= nextAt - step * 0.25) p = t;
                lastPresent = t;
            } else if (fi.LastMouseUpdateTime.QuadPart && fi.PointerPosition.Visible) {
                double t = double(fi.LastMouseUpdateTime.QuadPart - start.QuadPart) / freq.QuadPart;
                if (t - lastPresent > step * 2 && t >= nextAt - step * 0.25) p = t;
            }
            if (p >= 0 && p > sent - period * 0.5) {
                // space timestamps by whole screen refreshes, drifting slowly toward the real time
                double at = p;
                if (sent >= 0) {
                    at = sent + std::max(1LL, std::llround((p - sent) / period)) * period;
                    at += (p - at) * 0.02;
                }
                std::lock_guard<std::mutex> lock(mx);
                if (spare.empty()) missed++;
                else {
                    int i = spare.back(); spare.pop_back();
                    ctx->CopyResource(ring[i].Get(), clean.Get());
                    ready.push_back({ i, at });
                    sent = at; nextAt = std::max(nextAt + step, p + step * 0.5);
                }
            }
            dup->ReleaseFrame();
        }
        if (tick) CloseHandle(tick);
    }) };

    DXGI_OUTPUT_DESC od; OK(output->GetDesc(&od));
    Pointer pointer; pointer.Init(dev.Get(), ctx.Get(), comp.Get(), od.DesktopCoordinates);

    while (!stopFlag) {
        QueryPerformanceCounter(&now);
        elapsed = double(now.QuadPart - start.QuadPart) / freq.QuadPart;
        double pts = -1;
        if (changed) throw std::wstring(L"Display resolution changed; recording stopped.");
        {
            std::lock_guard<std::mutex> lock(mx);
            if (!ready.empty()) {
                if (cur >= 0) spare.push_back(cur);
                cur = ready.front().first;
                if (ready.front().second > lastPts) pts = ready.front().second;
                ready.pop_front();
            }
        }

        if (pts < 0 && elapsed - std::max(lastPts, 0.0) >= 0.1) pts = elapsed; // still screen
        if (pts < 0) { // nothing new: short nap
            LARGE_INTEGER nap; nap.QuadPart = -40000;
            if (timer && SetWaitableTimer(timer, &nap, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
            else Sleep(4);
        } else {
        lastPts = pts;
        ComPtr<IMFSample> sample;
        HRESULT hr = pool->AllocateSample(&sample);
        if (hr == MF_E_SAMPLEALLOCATOR_EMPTY) dropped++;
        else {
            Check(hr, L"AllocateSample");
            CURSORINFO ci{ sizeof(ci) };
            bool cursor = GetCursorInfo(&ci) && ci.flags == CURSOR_SHOWING;
            if (cursor) {
                ctx->CopyResource(comp.Get(), cur < 0 ? clean.Get() : ring[cur].Get());
                pointer.Draw(ci);
            }
            ComPtr<IMFMediaBuffer> mb; ComPtr<IMFDXGIBuffer> gb; ComPtr<ID3D11Texture2D> nv; UINT slice;
            OK(sample->GetBufferByIndex(0, &mb)); OK(mb.As(&gb));
            OK(gb->GetResource(IID_PPV_ARGS(&nv))); OK(gb->GetSubresourceIndex(&slice));
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{ D3D11_VPOV_DIMENSION_TEXTURE2D };
            auto& ov = views[nv.Get()];
            if (!ov) OK(vdev->CreateVideoProcessorOutputView(nv.Get(), ve.Get(), &ovd, &ov));
            D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = cursor ? iv.Get() : ivClean.Get();
            OK(vctx->VideoProcessorBlt(vp.Get(), ov.Get(), 0, 1, &st));
            ComPtr<IMF2DBuffer> b2; DWORD bytes; OK(mb.As(&b2)); OK(b2->GetContiguousLength(&bytes)); mb->SetCurrentLength(bytes);
            sample->SetSampleTime((long long)(pts * 1e7));
            sample->SetSampleDuration(10000000 / c.fps);
            OK(writer->WriteSample(vs, sample.Get()));
            written++;
        }
        }
        if (!src.empty()) WriteAudio(writer.Get(), as, src, audioDone, std::max(0LL, (long long)((elapsed - 0.2) * 48000)));

        if (elapsed - lastStat >= 1) {
            FILETIME a, b, k, u; GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u);
            long long cpu = ((long long)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((long long)u.dwHighDateTime << 32 | u.dwLowDateTime);
            double span = elapsed - lastStat;
            WIN32_FILE_ATTRIBUTE_DATA fd{}; GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fd);
            unsigned long long size = (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
            wchar_t s[300];
            swprintf_s(s, L"REC %02d:%02d  hardware H.264 %ux%u\nCapture %.0f fps   Encode %.0f fps   Dropped %lld   Missed %lld\nAvg %.1f Mbps   CPU %.1f%%",
                (int)elapsed / 60, (int)elapsed % 60, ow, oh, (captured.load() - lastCap) / span, (written - lastWr) / span, dropped, missed.load(),
                size * 8 / elapsed / 1e6, (cpu - lastCpu) / (span * 1e7 * si.dwNumberOfProcessors) * 100);
            std::wstring text = s;
            for (auto& a : src) if (a.mic) {
                text += L"\nMic input peak: " + std::to_wstring((int)(20 * std::log10(a.inPeak + 1e-6f))) + L" dB";
                a.inPeak = 0;
            }
            Post(WM_STAT, text);
            lastStat = elapsed; lastCap = captured.load(); lastWr = written; lastCpu = cpu;
        }
    }
    if (!src.empty()) WriteAudio(writer.Get(), as, src, audioDone, (long long)((lastPts + 1.0 / c.fps) * 48000), 1);
    for (auto& a : src) a.client->Stop();
    if (timer) CloseHandle(timer);
    OK(writer->Finalize());
    Post(WM_STAT, L"Saved " + path + L"\nDropped frames: " + std::to_wstring(dropped) + L"   Missed: " + std::to_wstring(missed.load()));
}

static int Sel(HWND h) { return (int)SendMessageW(h, CB_GETCURSEL, 0, 0); }
static void Start() {
    if (running) return;
    const int fps[] = { 30,45,50,60 }, rate[] = { 12,20,30,50 }, res[] = { 0,900,720 };
    Cfg c{ Sel(cMon), fps[Sel(cFps)], rate[Sel(cRate)], res[Sel(cRes)], Sel(cAud), folder };
    int m = Sel(cMic); if (m >= 0 && m < (int)micIds.size()) c.mic = micIds[m];
    c.denoise = SendMessageW(kClean, BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.separate = SendMessageW(kSep, BM_GETCHECK, 0, 0) == BST_CHECKED;
    if (worker.joinable()) worker.join();
    stopFlag = false; running = true;
    EnableWindow(bRec, FALSE); EnableWindow(bStop, TRUE); SetWindowTextW(sStat, L"Starting...");
    worker = std::thread([c] {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        CoInitializeEx(nullptr, COINIT_MULTITHREADED); MFStartup(MF_VERSION);
        SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
        try { Record(c); } catch (const std::wstring& e) { Post(WM_STAT, L"ERROR: " + e); }
        SetThreadExecutionState(ES_CONTINUOUS); MFShutdown(); CoUninitialize();
        PostMessageW(win, WM_DONE, 0, 0);
    });
}

static HWND Make(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id = 0) {
    HWND c = CreateWindowW(cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, win, (HMENU)(INT_PTR)id, nullptr, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), 0); return c;
}
static HWND Combo(const wchar_t* label, int y, std::initializer_list<const wchar_t*> items, int def) {
    Make(L"STATIC", label, 0, 16, y + 4, 90, 20);
    HWND c = Make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 110, y, 250, 200);
    for (auto s : items) SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)s);
    SendMessageW(c, CB_SETCURSEL, def, 0); return c;
}

static void ShowMics() {
    int old = Sel(cMic); std::wstring keep = old >= 0 && old < (int)micIds.size() ? micIds[old] : L"";
    SendMessageW(cMic, CB_RESETCONTENT, 0, 0); micIds.clear();
    ComPtr<IMMDeviceEnumerator> en; ComPtr<IMMDeviceCollection> list; UINT count = 0;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
        SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, list.GetAddressOf()))) list->GetCount(&count);
    const PROPERTYKEY friendly{ { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };
    int pick = 0;
    for (UINT i = 0; i < count; i++) {
        ComPtr<IMMDevice> d; ComPtr<IPropertyStore> props; LPWSTR id = nullptr; PROPVARIANT v; PropVariantInit(&v);
        if (FAILED(list->Item(i, &d)) || FAILED(d->GetId(&id))) continue;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &props))) props->GetValue(friendly, &v);
        if (keep == id) pick = (int)micIds.size();
        micIds.push_back(id);
        SendMessageW(cMic, CB_ADDSTRING, 0, (LPARAM)(v.vt == VT_LPWSTR ? v.pwszVal : L"Microphone"));
        PropVariantClear(&v); CoTaskMemFree(id);
    }
    SendMessageW(cMic, CB_SETCURSEL, pick, 0);
    int show = (Sel(cAud) & 2) ? SW_SHOW : SW_HIDE;
    for (HWND h : { lMic, cMic, kClean, kSep }) ShowWindow(h, show);
}
static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    static HBRUSH dark = CreateSolidBrush(RGB(30, 30, 34));
    switch (m) {
    case WM_CTLCOLORSTATIC: SetTextColor((HDC)w, RGB(230, 230, 230)); SetBkColor((HDC)w, RGB(30, 30, 34)); return (LRESULT)dark;
    case WM_HOTKEY: if (running) stopFlag = true; else Start(); return 0;
    case WM_COMMAND:
        if (LOWORD(w) == 4 && HIWORD(w) == CBN_SELCHANGE) ShowMics();
        if (LOWORD(w) == 1) Start();
        if (LOWORD(w) == 2) stopFlag = true;
        if (LOWORD(w) == 3) {
            BROWSEINFOW bi{}; bi.hwndOwner = h; bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
            if (PIDLIST_ABSOLUTE p = SHBrowseForFolderW(&bi)) {
                wchar_t b[MAX_PATH]; if (SHGetPathFromIDListW(p, b)) { folder = b; SetWindowTextW(sDir, b); }
                CoTaskMemFree(p);
            }
        }
        return 0;
    case WM_STAT: { auto s = (std::wstring*)l; SetWindowTextW(sStat, s->c_str()); delete s; return 0; }
    case WM_DONE: worker.join(); running = false; EnableWindow(bRec, TRUE); EnableWindow(bStop, FALSE); return 0;
    case WM_CLOSE: stopFlag = true; if (worker.joinable()) worker.join(); DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc{}; wc.lpfnWndProc = Proc; wc.hInstance = inst; wc.lpszClassName = L"LiteRec";
    wc.hbrBackground = CreateSolidBrush(RGB(30, 30, 34)); wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    win = CreateWindowW(L"LiteRec", L"LiteRec", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT, CW_USEDEFAULT, 392, 498, nullptr, nullptr, inst, nullptr);
    BOOL on = TRUE; DwmSetWindowAttribute(win, 20, &on, sizeof(on));
    cMon = Combo(L"Monitor", 12, { L"Display 1 (primary GPU)", L"Display 2" }, 0);
    cFps = Combo(L"FPS", 44, { L"30", L"45", L"50", L"60" }, 3);
    cRate = Combo(L"Quality", 76, { L"Low - 12 Mbps", L"Medium - 20 Mbps", L"High - 30 Mbps", L"Max - 50 Mbps" }, 2);
    cRes = Combo(L"Resolution", 108, { L"Original", L"900p", L"720p" }, 0);
    cAud = Combo(L"Audio", 140, { L"None", L"Desktop", L"Microphone", L"Desktop + Microphone" }, 1);
    SetWindowLongPtrW(cAud, GWLP_ID, 4);
    lMic = Make(L"STATIC", L"Mic", 0, 16, 176, 90, 20);
    cMic = Make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 110, 172, 250, 200);
    kClean = Make(L"BUTTON", L"Studio voice", BS_AUTOCHECKBOX, 16, 208, 130, 22);
    kSep = Make(L"BUTTON", L"Save mic separately", BS_AUTOCHECKBOX, 160, 208, 200, 22);
    SetWindowTheme(kClean, L"", L""); SetWindowTheme(kSep, L"", L"");
    SendMessageW(kClean, BM_SETCHECK, BST_CHECKED, 0);
    ShowMics();
    PWSTR v = nullptr; SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &v); folder = v ? v : L"."; CoTaskMemFree(v);
    sDir = Make(L"STATIC", folder.c_str(), SS_PATHELLIPSIS, 16, 248, 250, 20);
    bDir = Make(L"BUTTON", L"Folder...", 0, 274, 244, 86, 26, 3);
    bRec = Make(L"BUTTON", L"RECORD", 0, 16, 282, 220, 52, 1);
    bStop = Make(L"BUTTON", L"STOP", WS_DISABLED, 244, 282, 116, 52, 2);
    sStat = Make(L"STATIC", L"Ready. Ctrl+Shift+F9 starts/stops.", 0, 16, 348, 350, 100);
    if (!RegisterHotKey(win, 1, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, VK_F9)) SetWindowTextW(sStat, L"Ctrl+Shift+F9 is taken by another app.");
    ShowWindow(win, show);
    MSG msg; while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
