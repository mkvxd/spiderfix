// Testes da DLL sem GPU: inclui o fonte e troca o driver por um falso.
// O device falso imita a Polaris: recusa (E_INVALIDARG) PSO depth-only cujo PS
// esta em g_bad, e responde feature levels ate g_fakeMaxFl.
#include "../src/SpiderD3D12Proxy.cpp"

#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

static int g_failures = 0;

static void Check(bool ok, const char* name, int line) {
    std::printf("%s: %s", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        std::printf(" (linha %d)", line);
        ++g_failures;
    }
    std::printf("\n");
}
#define CHECK(cond, name) Check((cond), (name), __LINE__)

// ---- Shaders: container DXBC minimo com chunk SFI0 opcional ----
static std::vector<unsigned char> MakeDxbc(unsigned char seed, bool withSfi0, uint64_t flags) {
    std::vector<unsigned char> b;
    auto u32 = [&b](uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<unsigned char>(v >> (8 * i)));
        }
    };
    b.insert(b.end(), { 'D', 'X', 'B', 'C' });
    for (int i = 0; i < 16; ++i) {
        b.push_back(static_cast<unsigned char>(seed + i)); // digest nao nulo
    }
    u32(1);                     // versao 1.0
    u32(0);                     // tamanho total (preenchido no fim)
    u32(withSfi0 ? 1u : 0u);    // numero de chunks
    if (withSfi0) {
        u32(36);                // offset do unico chunk: logo apos a tabela
        b.insert(b.end(), { 'S', 'F', 'I', '0' });
        u32(8);
        u32(static_cast<uint32_t>(flags));
        u32(static_cast<uint32_t>(flags >> 32));
    }
    uint32_t total = static_cast<uint32_t>(b.size());
    memcpy(&b[24], &total, 4);
    return b;
}

static const uint64_t kRovFlag = 0x1000; // D3D_SHADER_REQUIRES_ROVS
static std::vector<unsigned char> g_vsCode = MakeDxbc(0x50, false, 0);
static std::vector<unsigned char> g_rov = MakeDxbc(0x10, true, kRovFlag);
static std::vector<unsigned char> g_rov2 = MakeDxbc(0x20, true, kRovFlag | 0x800);
static std::vector<unsigned char> g_noRov = MakeDxbc(0x30, true, 0x800);
static std::vector<unsigned char> g_noRov2 = MakeDxbc(0x70, true, 0x800); // so no caso de stream
static std::vector<unsigned char> g_noInfo = MakeDxbc(0x40, false, 0);

static D3D12_SHADER_BYTECODE Code(const std::vector<unsigned char>& v) {
    return { v.data(), v.size() };
}

// ---- Driver falso ----
static D3D_FEATURE_LEVEL g_fakeMaxFl = D3D_FEATURE_LEVEL_12_0;
static const void* g_bad = nullptr;
static bool g_badAll = false; // recusa qualquer PS depth-only (caso com threads)
static std::atomic<int> g_psoCalls{0};
static std::atomic<bool> g_lastPsoHadPs{false};
static std::vector<unsigned char> g_lastStream; // ultimo stream que chegou ao driver
static int g_streamCalls = 0;
static int g_libCalls = 0;
static int g_cfsBCalls = 0;
static char g_fakeObject = 0; // PSO/objeto devolvido pelos fakes

static void SetBad(const void* p) { g_bad = p; }

static bool IsBad(const void* p) { return p && (g_badAll || p == g_bad); }

// Driver falso: recusa depth-only cujo PS esta em g_bad; senao devolve g_fakeObject.
static HRESULT FakePso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, void** pp) {
    if (d->NumRenderTargets == 0 && d->DSVFormat != DXGI_FORMAT_UNKNOWN &&
        d->PS.pShaderBytecode && d->PS.BytecodeLength && IsBad(d->PS.pShaderBytecode)) {
        *pp = nullptr;
        return E_INVALIDARG;
    }
    *pp = &g_fakeObject;
    return S_OK;
}

struct FakeDevice {
    void** vtbl;
    LONG ref;
};

static HRESULT STDMETHODCALLTYPE FakeQI(FakeDevice* self, REFIID riid, void** pp) {
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) ||
        riid == __uuidof(ID3D12Device) || riid == __uuidof(ID3D12Device1) ||
        riid == __uuidof(ID3D12Device2)) {
        *pp = self;
        InterlockedIncrement(&self->ref);
        return S_OK;
    }
    *pp = nullptr;
    return E_NOINTERFACE;
}
static HRESULT STDMETHODCALLTYPE ThirdPartyQI(FakeDevice*, REFIID, void**) { return E_NOINTERFACE; }
static ULONG STDMETHODCALLTYPE FakeAddRef(FakeDevice* self) {
    return static_cast<ULONG>(InterlockedIncrement(&self->ref));
}
static ULONG STDMETHODCALLTYPE FakeRelease(FakeDevice* self) {
    return static_cast<ULONG>(InterlockedDecrement(&self->ref));
}
// Corpos diferentes: o linker nao pode fundir (ICF) os slots de A e B.
static HRESULT STDMETHODCALLTYPE FakeStubA() { return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE FakeStubB() { return E_FAIL; }

static HRESULT STDMETHODCALLTYPE FakeCreateGps(FakeDevice*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d,
    REFIID, void** pp) {
    ++g_psoCalls;
    g_lastPsoHadPs = d->PS.pShaderBytecode != nullptr;
    return FakePso(d, pp);
}

static HRESULT FakeFeatureLevels(D3D12_FEATURE f, void* data) {
    if (f != D3D12_FEATURE_FEATURE_LEVELS) {
        return S_OK;
    }
    auto* fl = static_cast<D3D12_FEATURE_DATA_FEATURE_LEVELS*>(data);
    D3D_FEATURE_LEVEL best = static_cast<D3D_FEATURE_LEVEL>(0);
    for (UINT i = 0; i < fl->NumFeatureLevels; ++i) {
        D3D_FEATURE_LEVEL lv = fl->pFeatureLevelsRequested[i];
        if (lv <= g_fakeMaxFl && lv > best) {
            best = lv;
        }
    }
    if (!best) {
        return static_cast<HRESULT>(DXGI_ERROR_UNSUPPORTED);
    }
    fl->MaxSupportedFeatureLevel = best;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE FakeCfsA(FakeDevice*, D3D12_FEATURE f, void* data, UINT) {
    return FakeFeatureLevels(f, data);
}
static HRESULT STDMETHODCALLTYPE FakeCfsB(FakeDevice*, D3D12_FEATURE f, void* data, UINT) {
    ++g_cfsBCalls;
    return FakeFeatureLevels(f, data);
}

// Stream: recusa se algum subobjeto PS aponta para shader de g_bad.
static HRESULT STDMETHODCALLTYPE FakeCreateStream(FakeDevice*, const D3D12_PIPELINE_STATE_STREAM_DESC* d,
    REFIID, void** pp) {
    ++g_streamCalls;
    const unsigned char* p = static_cast<const unsigned char*>(d->pPipelineStateSubobjectStream);
    g_lastStream.assign(p, p + d->SizeInBytes);
    for (SIZE_T off = 0; off + 16 <= d->SizeInBytes; off += 8) {
        int type = 0;
        memcpy(&type, p + off, 4);
        const void* code = nullptr;
        memcpy(&code, p + off + 8, sizeof(code));
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS && IsBad(code)) {
            *pp = nullptr;
            return E_INVALIDARG;
        }
    }
    *pp = &g_fakeObject;
    return S_OK;
}

class FakeLib : public ID3D12PipelineLibrary1 {
public:
    LONG ref = 1;
    int destroys = 0; // quantas vezes a contagem chegou a zero
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12PipelineLibrary) ||
            riid == __uuidof(ID3D12PipelineLibrary1)) {
            *pp = static_cast<ID3D12PipelineLibrary1*>(this);
            AddRef();
            return S_OK;
        }
        *pp = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&ref)); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG c = InterlockedDecrement(&ref);
        if (c == 0) {
            ++destroys;
        }
        return static_cast<ULONG>(c);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE StorePipeline(LPCWSTR, ID3D12PipelineState*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE LoadGraphicsPipeline(LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d,
        REFIID, void** pp) override {
        ++g_libCalls;
        return FakePso(d, pp);
    }
    HRESULT STDMETHODCALLTYPE LoadComputePipeline(LPCWSTR, const D3D12_COMPUTE_PIPELINE_STATE_DESC*,
        REFIID, void**) override { return E_NOTIMPL; }
    SIZE_T STDMETHODCALLTYPE GetSerializedSize() override { return 0; }
    HRESULT STDMETHODCALLTYPE Serialize(void*, SIZE_T) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LoadPipeline(LPCWSTR, const D3D12_PIPELINE_STATE_STREAM_DESC* d,
        REFIID riid, void** pp) override {
        ++g_libCalls;
        return FakeCreateStream(nullptr, d, riid, pp);
    }
};
static FakeLib g_fakeLib;

static HRESULT STDMETHODCALLTYPE FakeCreateLib(FakeDevice*, const void*, SIZE_T, REFIID, void** pp) {
    g_fakeLib.AddRef();
    *pp = static_cast<ID3D12PipelineLibrary1*>(&g_fakeLib);
    return S_OK;
}

static void* g_vtA[64];
static void* g_vtB[64];
static void* g_vtC[64];
static FakeDevice g_devA = { g_vtA, 1 };
static FakeDevice g_devB = { g_vtB, 1 };
static FakeDevice g_devC = { g_vtC, 1 };
static FakeDevice* g_nextDevice = &g_devA;

static void FillVtable(void** vt, void* stub, void* cfs) {
    for (int i = 0; i < 64; ++i) {
        vt[i] = stub;
    }
    vt[0] = reinterpret_cast<void*>(&FakeQI);
    vt[1] = reinterpret_cast<void*>(&FakeAddRef);
    vt[2] = reinterpret_cast<void*>(&FakeRelease);
    vt[10] = reinterpret_cast<void*>(&FakeCreateGps);
    vt[13] = cfs;
    vt[44] = reinterpret_cast<void*>(&FakeCreateLib);
    vt[47] = reinterpret_cast<void*>(&FakeCreateStream);
}

static HRESULT WINAPI FakeCreateDevice(IUnknown*, D3D_FEATURE_LEVEL fl, REFIID, void** pp) {
    if (fl > g_fakeMaxFl) {
        return static_cast<HRESULT>(DXGI_ERROR_UNSUPPORTED);
    }
    if (!pp) {
        return S_FALSE;
    }
    InterlockedIncrement(&g_nextDevice->ref);
    *pp = g_nextDevice;
    return S_OK;
}

// ---- Chamadas pelos slots hookados ----
static D3D12_GRAPHICS_PIPELINE_STATE_DESC DepthDesc(const std::vector<unsigned char>& ps) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d {};
    d.VS = Code(g_vsCode);
    d.PS = Code(ps);
    d.NumRenderTargets = 0;
    d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    d.SampleDesc.Count = 1;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    return d;
}

static HRESULT CallGps(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
    void* out = nullptr;
    auto fn = reinterpret_cast<CreateGraphicsPipelineState_t>(g_vtA[10]);
    return fn(reinterpret_cast<ID3D12Device*>(&g_devA), &d, __uuidof(ID3D12PipelineState), &out);
}

static HRESULT CallCfs(void** vt, FakeDevice* dev, D3D12_FEATURE f, void* data, UINT size) {
    auto fn = reinterpret_cast<CheckFeatureSupport_t>(vt[13]);
    return fn(reinterpret_cast<ID3D12Device*>(dev), f, data, size);
}

static HRESULT QueryLevels(std::vector<D3D_FEATURE_LEVEL> req, D3D_FEATURE_LEVEL* maxOut) {
    D3D12_FEATURE_DATA_FEATURE_LEVELS fl {};
    fl.NumFeatureLevels = static_cast<UINT>(req.size());
    fl.pFeatureLevelsRequested = req.data();
    HRESULT hr = CallCfs(g_vtA, &g_devA, D3D12_FEATURE_FEATURE_LEVELS, &fl, static_cast<UINT>(sizeof(fl)));
    *maxOut = fl.MaxSupportedFeatureLevel;
    return hr;
}

// Layout de stream igual ao d3dx12: cada subobjeto alinhado a ponteiro.
struct alignas(void*) SubCode { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t; D3D12_SHADER_BYTECODE v; };
struct alignas(void*) SubFmt { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t; DXGI_FORMAT v; };
struct alignas(void*) SubRt { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t; D3D12_RT_FORMAT_ARRAY v; };
struct StreamNoRt { SubCode vs; SubCode ps; SubFmt dsv; };
struct StreamRt0 { SubCode vs; SubCode ps; SubFmt dsv; SubRt rt; };

template<typename S>
static HRESULT CallStream(S& s) {
    D3D12_PIPELINE_STATE_STREAM_DESC d { sizeof(S), &s };
    void* out = nullptr;
    auto fn = reinterpret_cast<CreatePipelineState_t>(g_vtA[47]);
    return fn(reinterpret_cast<ID3D12Device2*>(&g_devA), &d, __uuidof(ID3D12PipelineState), &out);
}

static StreamNoRt MakeStreamNoRt(const std::vector<unsigned char>& ps) {
    StreamNoRt s {};
    s.vs = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, Code(g_vsCode) };
    s.ps = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, Code(ps) };
    s.dsv = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT_D32_FLOAT };
    return s;
}

static StreamRt0 MakeStreamRt0(const std::vector<unsigned char>& ps) {
    StreamRt0 s {};
    s.vs = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, Code(g_vsCode) };
    s.ps = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, Code(ps) };
    s.dsv = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT_D32_FLOAT };
    s.rt.t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
    return s;
}

// ---- MessageBox: hook de terceiro ja instalado na IAT ----
static int g_prevHookCalls = 0;
static int WINAPI PrevHookW(HWND, LPCWSTR, LPCWSTR, UINT) {
    ++g_prevHookCalls;
    return 42;
}

static ULONGLONG FileSize(const wchar_t* path) {
    WIN32_FILE_ATTRIBUTE_DATA a {};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a)) {
        return 0;
    }
    return (static_cast<ULONGLONG>(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
}

static bool LogHas(const char* text) {
    wchar_t path[MAX_PATH] {};
    PathNextToSelf(L"spiderfix.log", path, MAX_PATH);
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::string s(1 << 20, '\0');
    DWORD n = 0;
    BOOL ok = ReadFile(h, &s[0], static_cast<DWORD>(s.size()), &n, nullptr);
    CloseHandle(h);
    s.resize(ok ? n : 0);
    return s.find(text) != std::string::npos;
}

static void TestPsUsesRovParser() {
    CHECK(PsUsesRov(Code(g_rov)) == 1 && PsUsesRov(Code(g_noRov)) == 0 && PsUsesRov(Code(g_noInfo)) == -1,
        "SFI0: ROV, sem ROV e sem chunk");
    auto patched = [](size_t at, uint32_t v) {
        std::vector<unsigned char> b = g_rov;
        memcpy(&b[at], &v, 4);
        return b;
    };
    std::vector<unsigned char> badCount = patched(28, 0xFFFFFFFFu);
    std::vector<unsigned char> badOffset = patched(32, static_cast<uint32_t>(g_rov.size() + 1));
    std::vector<unsigned char> nearEnd = patched(32, static_cast<uint32_t>(g_rov.size() - 8));
    std::vector<unsigned char> shortChunk = patched(40, 4); // tamanho do SFI0 < 8
    CHECK(PsUsesRov(Code(badCount)) == -1 && PsUsesRov(Code(badOffset)) == -1 &&
        PsUsesRov(Code(nearEnd)) == -1 && PsUsesRov(Code(shortChunk)) == -1,
        "SFI0: container malformado devolve sem informacao, sem ler fora do buffer");
}

static void TestLogRotation() {
    // Primeiro teste: nada logou ainda, o log abre agora e ve o tamanho semeado.
    wchar_t logPath[MAX_PATH] {};
    wchar_t oldPath[MAX_PATH] {};
    PathNextToSelf(L"spiderfix.log", logPath, MAX_PATH);
    PathNextToSelf(L"spiderfix.log.old", oldPath, MAX_PATH);
    HANDLE h = CreateFileW(logPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    std::vector<char> big(600 * 1024, 'x');
    DWORD written = 0;
    WriteFile(h, big.data(), static_cast<DWORD>(big.size()), &written, nullptr);
    CloseHandle(h);
    Log("teste de rotacao");
    CHECK(FileSize(oldPath) >= big.size() && FileSize(logPath) < 4096,
        "log acima de 512 KB vira spiderfix.log.old e um novo comeca");
}

static void TestMessageBox() {
    // Garante MessageBoxW na IAT deste exe, como no jogo.
    volatile auto keepImport = &MessageBoxW;
    (void)keepImport;
    void* ignored = nullptr;
    CHECK(PatchImport("user32.dll", "MessageBoxW", reinterpret_cast<void*>(&PrevHookW), &ignored),
        "setup: IAT do teste tem MessageBoxW");
    InitMsgboxPatch(nullptr, nullptr, nullptr);
    bool chained = g_originalMessageBoxW == reinterpret_cast<MessageBoxW_t>(&PrevHookW);
    CHECK(chained, "E5: hook de MessageBox guarda o hook anterior da IAT");
    if (chained) { // Sem encadear, a chamada abriria um dialogo real e travaria o teste.
        int r = HookedMessageBoxW(nullptr, L"Arquivo salvo.", L"Info", MB_OK);
        CHECK(r == 42 && g_prevHookCalls == 1, "E5: dialogo repassado chega ao hook anterior");
    }

    g_msgboxPatchTick = GetTickCount64();
    CHECK(!IsGpuCompatibilityWarning(
        L"Not enough video memory. The minimum requirement is 6 GB of VRAM.", L"Marvel's Spider-Man 2"),
        "E4: aviso de memoria de video nunca e suprimido");
    CHECK(IsGpuCompatibilityWarning(
        L"Your graphics card does not meet the minimum requirements.", L"Marvel's Spider-Man 2"),
        "E4: aviso de requisito de GPU continua suprimido");
}

static void TestCreateAndFeatureLevels() {
    g_fakeMaxFl = D3D_FEATURE_LEVEL_12_0;
    g_nextDevice = &g_devA;
    void* dev = nullptr;
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_1, __uuidof(ID3D12Device), &dev);
    CHECK(hr == S_OK && dev == &g_devA, "placa 12_0 recebe device quando o jogo pede 12_1");
    CHECK(g_vtA[10] == reinterpret_cast<void*>(&HookedCreateGraphicsPipelineState) &&
        g_vtA[13] == reinterpret_cast<void*>(&HookedCheckFeatureSupport) &&
        g_vtA[44] == reinterpret_cast<void*>(&HookedCreatePipelineLibrary) &&
        g_vtA[47] == reinterpret_cast<void*>(&HookedCreatePipelineStateStream),
        "vtable do device recebe os quatro hooks");

    D3D_FEATURE_LEVEL mx = static_cast<D3D_FEATURE_LEVEL>(0);
    hr = QueryLevels({ D3D_FEATURE_LEVEL_12_1 }, &mx);
    CHECK(hr == S_OK && mx == D3D_FEATURE_LEVEL_12_0, "placa 12_0: consulta so de 12_1 responde 12_0");

    g_fakeMaxFl = D3D_FEATURE_LEVEL_11_1;
    hr = QueryLevels({ D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1 }, &mx);
    CHECK(hr == S_OK && mx == D3D_FEATURE_LEVEL_11_1, "E3: placa 11_1 nao e anunciada como 12_0");
    hr = QueryLevels({ D3D_FEATURE_LEVEL_12_1 }, &mx);
    CHECK(hr == static_cast<HRESULT>(DXGI_ERROR_UNSUPPORTED),
        "E3: placa 11_1, consulta so de 12_1 devolve o erro do driver");

    void* dev2 = nullptr;
    hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_1, __uuidof(ID3D12Device), &dev2);
    CHECK(FAILED(hr) && dev2 == nullptr, "E3: placa 11_1 nao recebe device quando o jogo pede 12_1");
    hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_1, __uuidof(ID3D12Device), nullptr);
    CHECK(FAILED(hr), "E3: sonda (ppDevice nulo) em placa 11_1 nao finge suporte");
    hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), &dev2);
    CHECK(hr == S_OK && dev2 == &g_devA, "placa 11_1 ainda cria device quando o jogo pede 11_0");
    g_fakeMaxFl = D3D_FEATURE_LEVEL_12_0;
}

static void TestGraphicsPso() {
    SetBad(g_rov.data());
    g_psoCalls = 0;
    HRESULT hr = CallGps(DepthDesc(g_rov));
    CHECK(hr == S_OK && g_psoCalls == 2 && !g_lastPsoHadPs, "PSO depth-only com ROV recusado e recriado sem PS");
    CHECK(LogHas("(recusa levou ") && LogHas("ROV=sim"), "D1/E2: log mostra o tempo da recusa e que o PS usa ROV");

    g_psoCalls = 0;
    hr = CallGps(DepthDesc(g_rov));
    CHECK(hr == S_OK && g_psoCalls == 1 && !g_lastPsoHadPs,
        "D1: PS que ja falhou vai direto sem PS, sem compilacao condenada");

    SetBad(g_noRov.data());
    g_psoCalls = 0;
    hr = CallGps(DepthDesc(g_noRov));
    CHECK(hr == S_OK && g_psoCalls == 2 && LogHas("ROV=nao"),
        "E2: PS sem ROV recusado tambem e refeito (jogo vivo) e o log marca ROV=nao");

    // Sem ROV a recusa nao e motivo para lembrar: quando o driver passa a
    // aceitar, o shader volta a rodar.
    SetBad(nullptr);
    g_psoCalls = 0;
    hr = CallGps(DepthDesc(g_noRov));
    CHECK(hr == S_OK && g_psoCalls == 1 && g_lastPsoHadPs, "PS sem ROV recusado uma vez volta a ser criado COM PS");

    SetBad(g_noInfo.data());
    g_psoCalls = 0;
    hr = CallGps(DepthDesc(g_noInfo));
    CHECK(hr == S_OK && g_psoCalls == 2 && LogHas("ROV=sem SFI0"), "E2: PS sem SFI0 refeito, log marca sem SFI0");

    SetBad(g_rov.data());
    D3D12_GRAPHICS_PIPELINE_STATE_DESC withRt = DepthDesc(g_rov);
    withRt.NumRenderTargets = 1;
    withRt.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    g_psoCalls = 0;
    hr = CallGps(withRt);
    CHECK(hr == S_OK && g_psoCalls == 1 && g_lastPsoHadPs, "PSO com render target nao e tocado");
}

static void TestStreamPso() {
    SetBad(g_rov2.data());
    StreamNoRt noRt = MakeStreamNoRt(g_rov2);
    g_streamCalls = 0;
    HRESULT hr = CallStream(noRt);
    CHECK(hr == S_OK && g_streamCalls == 2, "E1: stream sem subobjeto de RT conta como depth-only");

    g_streamCalls = 0;
    hr = CallStream(noRt);
    CHECK(hr == S_OK && g_streamCalls == 1, "D1: stream com PS que ja falhou vai direto sem PS");

    SetBad(g_noRov2.data());
    StreamRt0 rt0 = MakeStreamRt0(g_noRov2);
    g_streamCalls = 0;
    hr = CallStream(rt0);
    CHECK(hr == S_OK && g_streamCalls == 2, "stream depth-only com RT zerado e PS sem ROV tambem e refeito");
}

static void TestPipelineLibrary() {
    void* lib = nullptr;
    auto create = reinterpret_cast<CreatePipelineLibrary_t>(g_vtA[44]);
    HRESULT hr = create(reinterpret_cast<ID3D12Device*>(&g_devA), nullptr, 0,
        __uuidof(ID3D12PipelineLibrary), &lib);
    CHECK(hr == S_OK && lib && lib != static_cast<ID3D12PipelineLibrary1*>(&g_fakeLib),
        "biblioteca de PSO volta encapsulada");
    if (!lib) {
        return;
    }
    auto* wrapped = static_cast<ID3D12PipelineLibrary*>(lib);
    void* out = nullptr;

    SetBad(g_rov.data());
    g_libCalls = 0;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = DepthDesc(g_rov);
    hr = wrapped->LoadGraphicsPipeline(L"y", &d, __uuidof(ID3D12PipelineState), &out);
    CHECK(hr == S_OK && g_libCalls == 2, "biblioteca refaz depth-only recusado sem PS");

    static std::vector<unsigned char> streamPs = MakeDxbc(0xD0, true, kRovFlag);
    SetBad(streamPs.data());
    StreamNoRt s = MakeStreamNoRt(streamPs);
    D3D12_PIPELINE_STATE_STREAM_DESC sd { sizeof(s), &s };
    g_libCalls = 0;
    hr = static_cast<ID3D12PipelineLibrary1*>(wrapped)->LoadPipeline(L"z", &sd,
        __uuidof(ID3D12PipelineState), &out);
    CHECK(hr == S_OK && g_libCalls == 2, "biblioteca refaz stream depth-only recusado sem PS");
    wrapped->Release();
}

static void TestUnknownVtable() {
    // Segundo device com vtable propria (outra camada), depois uma copia dela
    // feita por um overlay que tambem trocou QueryInterface (slot 0).
    g_nextDevice = &g_devB;
    void* dev = nullptr;
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_1, __uuidof(ID3D12Device), &dev);
    CHECK(hr == S_OK && dev == &g_devB, "setup: segundo device registrado");
    g_nextDevice = &g_devA;

    memcpy(g_vtC, g_vtB, sizeof(g_vtC));
    g_vtC[0] = reinterpret_cast<void*>(&ThirdPartyQI);
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts {};
    g_cfsBCalls = 0;
    hr = CallCfs(g_vtC, &g_devC, D3D12_FEATURE_D3D12_OPTIONS, &opts, static_cast<UINT>(sizeof(opts)));
    CHECK(hr == S_OK && g_cfsBCalls == 1,
        "E6: vtable copiada por overlay usa a tabela registrada mais parecida, sem E_FAIL");

    // Copia que nao bate com a maioria de nenhuma registrada: recusa, nunca chuta.
    for (int s = 0; s < 30; ++s) {
        if (s != 10 && s != 13) {
            g_vtC[s] = reinterpret_cast<void*>(&ThirdPartyQI);
        }
    }
    g_cfsBCalls = 0;
    hr = CallCfs(g_vtC, &g_devC, D3D12_FEATURE_D3D12_OPTIONS, &opts, static_cast<UINT>(sizeof(opts)));
    CHECK(hr == E_FAIL && g_cfsBCalls == 0, "E6: sem maioria entre varias tabelas a chamada e recusada");
}

// ---- Terceiro copia a vtable ja patchada e poe o hook dele no slot 10 ----
static void* g_vtCopy[64];
static void* g_vtRestored[64];
static void* g_vtOrphan[64];
static FakeDevice g_devCopy = { g_vtCopy, 1 };
static FakeDevice g_devRestored = { g_vtRestored, 1 };
static FakeDevice g_devOrphan = { g_vtOrphan, 1 };
static CreateGraphicsPipelineState_t g_thirdNext = nullptr;
static int g_thirdCalls = 0;
static int g_thirdDepth = 0;

static HRESULT STDMETHODCALLTYPE ThirdPartyGps(ID3D12Device* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d,
    REFIID riid, void** pp) {
    ++g_thirdCalls;
    if (g_thirdDepth > 2) {
        return E_ABORT; // Recursao: falha o teste em vez de estourar a pilha.
    }
    ++g_thirdDepth;
    HRESULT hr = g_thirdNext(self, d, riid, pp);
    --g_thirdDepth;
    return hr;
}

static HRESULT CallSlot10(void** vt, FakeDevice* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
    void* out = nullptr;
    auto fn = reinterpret_cast<CreateGraphicsPipelineState_t>(vt[10]);
    return fn(reinterpret_cast<ID3D12Device*>(dev), &d, __uuidof(ID3D12PipelineState), &out);
}

static void TestCopiedVtable() {
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts {};
    UINT optsSize = static_cast<UINT>(sizeof(opts));

    memcpy(g_vtCopy, g_vtA, sizeof(g_vtCopy));
    g_thirdNext = reinterpret_cast<CreateGraphicsPipelineState_t>(g_vtCopy[10]);
    g_vtCopy[10] = reinterpret_cast<void*>(&ThirdPartyGps);
    PatchDeviceMethods(reinterpret_cast<IUnknown*>(&g_devCopy));
    SetBad(nullptr);
    g_psoCalls = 0;
    HRESULT hr = CallSlot10(g_vtCopy, &g_devCopy, DepthDesc(g_noInfo));
    CHECK(hr == S_OK && g_thirdCalls == 1 && g_psoCalls == 1,
        "vtable copiada com hook de terceiro: sem recursao, chega ao driver uma vez");
    hr = CallCfs(g_vtCopy, &g_devCopy, D3D12_FEATURE_D3D12_OPTIONS, &opts, optsSize);
    CHECK(hr == S_OK, "vtable copiada com hook de terceiro: CheckFeatureSupport segue funcionando");

    memcpy(g_vtRestored, g_vtA, sizeof(g_vtRestored));
    g_vtRestored[10] = reinterpret_cast<void*>(&FakeCreateGps);
    PatchDeviceMethods(reinterpret_cast<IUnknown*>(&g_devRestored));
    SetBad(g_rov.data());
    g_psoCalls = 0;
    hr = CallSlot10(g_vtRestored, &g_devRestored, DepthDesc(g_rov));
    CHECK(hr == S_OK && g_psoCalls >= 1 && !g_lastPsoHadPs,
        "vtable copiada com slot 10 restaurado: retry depth-only volta a valer");
    hr = CallCfs(g_vtRestored, &g_devRestored, D3D12_FEATURE_D3D12_OPTIONS, &opts, optsSize);
    CHECK(hr == S_OK, "vtable copiada com slot 10 restaurado: CheckFeatureSupport segue funcionando");

    // Copia sem maioria com nenhuma registrada: nao adivinha, nao patcha.
    memcpy(g_vtOrphan, g_vtA, sizeof(g_vtOrphan));
    for (int s = 0; s < 44; ++s) {
        if (s > 2 && s != 10 && s != 13) {
            g_vtOrphan[s] = reinterpret_cast<void*>(&ThirdPartyQI);
        }
    }
    g_vtOrphan[10] = reinterpret_cast<void*>(&FakeCreateGps);
    size_t before = g_vhookCount.load();
    PatchDeviceMethods(reinterpret_cast<IUnknown*>(&g_devOrphan));
    CHECK(g_vhookCount.load() == before && g_vtOrphan[10] == reinterpret_cast<void*>(&FakeCreateGps),
        "vtable com nossos hooks e sem original conhecido nao e registrada nem patchada");
}

static void TestPipelineLibraryRefs() {
    LONG keep = g_fakeLib.ref;
    g_fakeLib.ref = 0; // A unica referencia do real passa a ser a do chamador.
    g_fakeLib.destroys = 0;
    void* lib = nullptr;
    auto create = reinterpret_cast<CreatePipelineLibrary_t>(g_vtA[44]);
    create(reinterpret_cast<ID3D12Device*>(&g_devA), nullptr, 0, __uuidof(ID3D12PipelineLibrary), &lib);
    if (!lib) {
        CHECK(false, "setup: biblioteca para contagem de referencias");
        return;
    }
    auto* wrapped = static_cast<ID3D12PipelineLibrary*>(lib);
    const IID iids[] = { __uuidof(IUnknown), __uuidof(ID3D12Object), __uuidof(ID3D12DeviceChild),
        __uuidof(ID3D12PipelineLibrary), __uuidof(ID3D12PipelineLibrary1) };
    bool same = true;
    for (const IID& iid : iids) {
        void* q = nullptr;
        same = wrapped->QueryInterface(iid, &q) == S_OK && q == lib && same;
    }
    ULONG c = 0;
    for (size_t i = 0; i < sizeof(iids) / sizeof(iids[0]); ++i) {
        c = wrapped->Release();
    }
    CHECK(same && c == 1 && g_fakeLib.destroys == 0, "QI da biblioteca devolve o wrapper e conta uma ref por vez");
    c = wrapped->Release();
    CHECK(c == 0 && g_fakeLib.destroys == 1 && g_fakeLib.ref == 0,
        "ultimo Release da biblioteca solta o objeto real uma unica vez");
    g_fakeLib.ref = keep;
}

static void* g_vtNative[64];
static FakeDevice g_devNative = { g_vtNative, 1 };

static void TestNative121Bypass() {
    // A sonda e guardada por adaptador: esvazia o cache para o falso 12_1 ser
    // consultado e devolve o estado depois.
    size_t probes = g_probeCount;
    AdapterProbe first = g_probes[0];
    g_probeCount = 0;
    g_fakeMaxFl = D3D_FEATURE_LEVEL_12_1;
    FillVtable(g_vtNative, reinterpret_cast<void*>(&FakeStubA), reinterpret_cast<void*>(&FakeCfsA));
    g_nextDevice = &g_devNative;
    void* dev = nullptr;
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_1, __uuidof(ID3D12Device), &dev);
    CHECK(hr == S_OK && dev == &g_devNative &&
        g_vtNative[10] == reinterpret_cast<void*>(&FakeCreateGps) &&
        g_vtNative[13] == reinterpret_cast<void*>(&FakeCfsA) &&
        g_vtNative[44] == reinterpret_cast<void*>(&FakeCreateLib) &&
        g_vtNative[47] == reinterpret_cast<void*>(&FakeCreateStream),
        "placa 12_1 nativa: device entregue sem nenhum hook na vtable");
    g_probes[0] = first;
    g_probeCount = probes;
    g_fakeMaxFl = D3D_FEATURE_LEVEL_12_0;
    g_nextDevice = &g_devA;
}

static void TestStreamRebuild() {
    static std::vector<unsigned char> ps = MakeDxbc(0xC0, true, kRovFlag);
    SetBad(ps.data());
    StreamRt0 s = MakeStreamRt0(ps);
    HRESULT hr = CallStream(s);
    const unsigned char* o = reinterpret_cast<const unsigned char*>(&s);
    std::vector<unsigned char> want(o, o + offsetof(StreamRt0, ps));
    want.insert(want.end(), o + offsetof(StreamRt0, dsv), o + sizeof(s));
    CHECK(hr == S_OK && g_lastStream == want, "retry de stream manda o original menos exatamente o subobjeto PS");
}

// ---- Varias threads criando PSO depth-only pelos hooks ----
static const int kThreads = 8;
static const int kShared = 8;
static const int kOwn = 4;
static const int kRounds = 20;
static HANDLE g_go = nullptr;

struct Worker {
    std::vector<std::vector<unsigned char>>* shared;
    std::vector<std::vector<unsigned char>> own;
    int failures;
};

static DWORD WINAPI PsoWorker(void* arg) {
    Worker* w = static_cast<Worker*>(arg);
    WaitForSingleObject(g_go, INFINITE);
    for (int r = 0; r < kRounds; ++r) {
        for (const auto& ps : *w->shared) {
            w->failures += CallGps(DepthDesc(ps)) == S_OK ? 0 : 1;
        }
        for (const auto& ps : w->own) {
            w->failures += CallGps(DepthDesc(ps)) == S_OK ? 0 : 1;
        }
    }
    return 0;
}

static void TestThreadedPso() {
    unsigned char seed = 0x80;
    std::vector<std::vector<unsigned char>> shared;
    for (int i = 0; i < kShared; ++i) {
        shared.push_back(MakeDxbc(seed++, true, kRovFlag));
    }
    std::vector<Worker> workers(kThreads);
    for (Worker& w : workers) {
        w.shared = &shared;
        w.failures = 0;
        for (int i = 0; i < kOwn; ++i) {
            w.own.push_back(MakeDxbc(seed++, true, kRovFlag));
        }
    }
    g_badAll = true;
    g_psoCalls = 0;
    LONG retriesBefore = g_retryCount;
    g_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE threads[kThreads] {};
    for (int i = 0; i < kThreads; ++i) {
        threads[i] = CreateThread(nullptr, 0, &PsoWorker, &workers[static_cast<size_t>(i)], 0, nullptr);
    }
    SetEvent(g_go);
    WaitForMultipleObjects(kThreads, threads, TRUE, INFINITE);
    int failures = 0;
    for (int i = 0; i < kThreads; ++i) {
        CloseHandle(threads[i]);
        failures += workers[static_cast<size_t>(i)].failures;
    }
    CloseHandle(g_go);

    // Cada chamada e um retry; a compilacao recusada so se paga na primeira vez
    // de cada PS (no compartilhado, no maximo uma por thread que correu junto).
    const int total = kThreads * kRounds * (kShared + kOwn);
    const int extra = g_psoCalls - total;
    CHECK(failures == 0 && g_retryCount - retriesBefore == total,
        "threads: todo PSO depth-only criado e cada retry contado");
    CHECK(extra >= kShared + kThreads * kOwn && extra <= kThreads * (kShared + kOwn),
        "threads: PS ja recusado nao paga a compilacao condenada de novo");
    g_badAll = false;
}

static void TestWritableProtect() {
    auto pick = [](DWORD protect) {
        void* page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, protect);
        DWORD r = page ? WritableProtect(page) : 0;
        if (page) {
            VirtualFree(page, 0, MEM_RELEASE);
        }
        return r;
    };
    CHECK(pick(PAGE_EXECUTE) == PAGE_EXECUTE_READWRITE && pick(PAGE_EXECUTE_READ) == PAGE_EXECUTE_READWRITE &&
        pick(PAGE_EXECUTE_READWRITE) == PAGE_EXECUTE_READWRITE,
        "protecao de escrita preserva EXECUTE em pagina executavel");
    CHECK(pick(PAGE_READONLY) == PAGE_READWRITE && pick(PAGE_READWRITE) == PAGE_READWRITE,
        "protecao de escrita de pagina de dados e READWRITE");
}

int main() {
    FillVtable(g_vtA, reinterpret_cast<void*>(&FakeStubA), reinterpret_cast<void*>(&FakeCfsA));
    FillVtable(g_vtB, reinterpret_cast<void*>(&FakeStubB), reinterpret_cast<void*>(&FakeCfsB));
    SetEnvironmentVariableW(L"SPIDERFIX_FORCE", nullptr);
    SetEnvironmentVariableW(L"SPIDERFIX_LOG", nullptr);

    TestLogRotation();
    TestPsUsesRovParser();
    TestMessageBox(); // Antes do primeiro device: ele tambem patcha a IAT.

    if (!LoadOriginalD3D12()) {
        std::printf("FAIL: d3d12.dll do sistema nao carregou\n");
        return 1;
    }
    g_originalD3D12CreateDevice = &FakeCreateDevice;

    TestCreateAndFeatureLevels();
    TestGraphicsPso();
    TestStreamPso();
    TestPipelineLibrary();
    TestPipelineLibraryRefs();
    TestStreamRebuild();
    TestNative121Bypass();
    TestThreadedPso();
    TestUnknownVtable();
    TestCopiedVtable();
    TestWritableProtect();

    std::printf("falhas=%d\n", g_failures);
    return g_failures ? 1 : 0;
}
