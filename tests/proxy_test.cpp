// Testes da DLL sem GPU: inclui o fonte e troca o driver por um falso.
// O device falso imita a Polaris: recusa (E_INVALIDARG) PSO depth-only cujo PS
// esta em g_bad, e responde feature levels ate g_fakeMaxFl.
#include "../src/SpiderD3D12Proxy.cpp"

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
static int g_psoCalls = 0;
static bool g_lastPsoHadPs = false;
static int g_streamCalls = 0;
static int g_libCalls = 0;
static int g_cfsBCalls = 0;
static char g_fakeObject = 0; // PSO/objeto devolvido pelos fakes

static void SetBad(const void* p) { g_bad = p; }

static bool IsBad(const void* p) { return p && p == g_bad; }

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
    ULONG STDMETHODCALLTYPE Release() override { return static_cast<ULONG>(InterlockedDecrement(&ref)); }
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
    HRESULT STDMETHODCALLTYPE LoadPipeline(LPCWSTR, const D3D12_PIPELINE_STATE_STREAM_DESC*,
        REFIID, void**) override { return E_NOTIMPL; }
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
    TestUnknownVtable();

    std::printf("falhas=%d\n", g_failures);
    return g_failures ? 1 : 0;
}
