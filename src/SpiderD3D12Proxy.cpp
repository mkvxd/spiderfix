#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <atomic>
#include <new>
#include <dxgi.h>

// SpiderFix - proxy d3d12.dll para Marvel's Spider-Man 2 em GPU sem FL 12_1.
// Basta copiar a DLL para a pasta do jogo: nao ha arquivo de configuracao.
// Funcao principal: device em 12_0 quando o jogo pede 12_1, resposta 12_0 na
// consulta so de 12_1, retry de PSO depth-only, supressao do aviso de GPU.
// Opcoes por variavel de ambiente: SPIDERFIX_LOG=0, SPIDERFIX_FORCE=1.
//
// Limitacoes conhecidas (nao cobertas, sem quebrar o jogo):
// - Devices criados via D3D12GetInterface/DeviceFactory nao passam pelo fallback.
// - GPU abaixo de 12_0 nao e suportada: recebe o erro do driver, nunca um
//   device anunciado como 12_0 que travaria no primeiro recurso ausente.
// - IAT patch cobre user32.dll e API-set dialogbox do exe (MessageBoxA/W/ExA/ExW).
//   Delay-load, outras DLLs, MessageBoxIndirect e TaskDialog nao sao cobertos.
// - Aviso emitido antes do primeiro D3D12CreateDevice nao e suprimido (patch
//   em DllMain exigiria trabalho sob loader lock).
// - Nao finge D3D12_OPTIONS (ROV, conservative raster): mentir ali faria o
//   jogo usar recurso que a GPU nao tem e travar.
// - Retry remove o PS. Na RX 580 o driver recusa (E_INVALIDARG) PSO depth-only
//   cujo PS usa ROV (RasterizerOrdered*); clip/discard passa normal. Logo o
//   que se perde sao as escritas ROV desse passe. Jogo vivo > pixel perfeito.
//   O log marca se cada PS recusado declara ROV (chunk SFI0 do container),
//   para confirmar essa explicacao antes de restringir o retry.

#ifndef DXGI_ERROR_UNSUPPORTED
#define DXGI_ERROR_UNSUPPORTED 0x887A0004L
#endif

#define SPIDERFIX_VERSION 0x00010000u // v1.0.0

using D3D12CreateDevice_t = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using MessageBoxA_t = int(WINAPI*)(HWND, LPCSTR, LPCSTR, UINT);
using MessageBoxW_t = int(WINAPI*)(HWND, LPCWSTR, LPCWSTR, UINT);
using MessageBoxExA_t = int(WINAPI*)(HWND, LPCSTR, LPCSTR, UINT, WORD);
using MessageBoxExW_t = int(WINAPI*)(HWND, LPCWSTR, LPCWSTR, UINT, WORD);
using CheckFeatureSupport_t = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_FEATURE, void*, UINT);
using CreateGraphicsPipelineState_t = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC*,
    REFIID,
    void**);
using CreatePipelineState_t = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device2*,
    const D3D12_PIPELINE_STATE_STREAM_DESC*,
    REFIID,
    void**);
using CreatePipelineLibrary_t = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    const void*,
    SIZE_T,
    REFIID,
    void**);

// Indices na vtable contados na declaracao do SDK (d3d12.h): 10
// CreateGraphicsPipelineState e 13 CheckFeatureSupport (ID3D12Device, apos
// IUnknown 0-2 + ID3D12Object 3-6); 44 CreatePipelineLibrary
// (ID3D12Device1); 47 CreatePipelineState (ID3D12Device2, stream desc).
static constexpr size_t kCreateGraphicsPipelineStateVtableIndex = 10;
static constexpr size_t kCheckFeatureSupportVtableIndex = 13;
static constexpr size_t kCreatePipelineLibraryVtableIndex = 44;
static constexpr size_t kCreatePipelineStateVtableIndex = 47;
static constexpr size_t kMaxVtableHooks = 32;
static constexpr ULONGLONG kMaxLogBytes = 512 * 1024;

static INIT_ONCE g_d3d12InitOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_configOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_msgboxOnce = INIT_ONCE_STATIC_INIT;
static SRWLOCK g_devicePatchLock = SRWLOCK_INIT;
static SRWLOCK g_logLock = SRWLOCK_INIT;

static HMODULE g_originalD3D12 = nullptr;
static D3D12CreateDevice_t g_originalD3D12CreateDevice = nullptr;
static MessageBoxA_t g_originalMessageBoxA = nullptr;
static MessageBoxW_t g_originalMessageBoxW = nullptr;
static MessageBoxExA_t g_originalMessageBoxExA = nullptr;
static MessageBoxExW_t g_originalMessageBoxExW = nullptr;

// Originais por vtable: cada driver/layer tem a sua; chamar funcao de outra
// vtable com this estranho quebra. Hooks resolvem pela vtable do proprio self.
struct VtableHook {
    void* vtable;
    CheckFeatureSupport_t check;
    CreateGraphicsPipelineState_t pso;
    CreatePipelineState_t psoStream;
    CreatePipelineLibrary_t libCreate;
};
// Escrita so sob g_devicePatchLock (exclusivo); leitura sem lock: a entrada e
// preenchida antes de publicar o contador (release) e nunca muda depois.
static VtableHook g_vhooks[kMaxVtableHooks] = {};
static std::atomic<size_t> g_vhookCount{0};

// Tabela de repasse dos exports (ordem sincronizada com D3D12ProxyStubs.asm).
// Preenchida uma vez no InitOriginalD3D12; entradas ausentes ganham fallback
// local, entao o stub vira so jmp (preserva XMM0-3, sem unwind, sem chamada).
// D3D12DeviceRemovedExtendedData nao entra: na DLL real e export de DADOS.
static constexpr size_t kProcCount = 17; // 16 por nome + ordinal 99
extern "C" void* g_procs[kProcCount] = {};

static const char* const kProcNames[kProcCount - 1] = {
    "SetAppCompatStringPointer", "D3D12GetDebugInterface",
    "D3D12CoreCreateLayeredDevice", "D3D12CoreGetLayeredDeviceSize",
    "D3D12CoreRegisterLayers", "D3D12CreateRootSignatureDeserializer",
    "D3D12CreateVersionedRootSignatureDeserializer",
    "D3D12EnableExperimentalFeatures", "D3D12GetInterface",
    "D3D12PIXEventsReplaceBlock", "D3D12PIXGetThreadInfo",
    "D3D12PIXNotifyWakeFromFenceSignal", "D3D12PIXReportCounter",
    "D3D12SerializeRootSignature", "D3D12SerializeVersionedRootSignature",
    "GetBehaviorValue",
};
// true = retorna HRESULT (fallback E_NOTIMPL); false = ponteiro/void/SIZE_T/UINT64 (fallback 0).
static const bool kProcIsHResult[kProcCount] = {
    false, true, true, false, true, true, true, true, true,
    false, false, false, false, true, true, true,
    false, // ordinal 99
};

static HRESULT WINAPI SpiderFixNotImpl() { return E_NOTIMPL; }
static void* WINAPI SpiderFixZero() { return nullptr; }

static void* ProcFallback(size_t idx) {
    return kProcIsHResult[idx] ? reinterpret_cast<void*>(&SpiderFixNotImpl)
                               : reinterpret_cast<void*>(&SpiderFixZero);
}

alignas(64) static LONG g_featureLogBudget = 80;
alignas(64) static LONG g_psoFailureLogBudget = 80;

static LONG g_logDisabled = 0; // 1 = SPIDERFIX_LOG=0
static LONG g_force = 0;       // 1 = SPIDERFIX_FORCE=1: fix em qualquer GPU
static HANDLE g_hLog = INVALID_HANDLE_VALUE;
static ULONGLONG g_logBytes = 0;
static LONG g_logFull = 0;
static wchar_t g_logPath[MAX_PATH] = {};

// "<pasta da proxy>\name". Falha (sem fallback relativo ao CWD) se nao couber
// em cap: GetModuleFileNameW trunca e ainda devolve sucesso.
static bool PathNextToSelf(const wchar_t* name, wchar_t* out, size_t cap) {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&PathNextToSelf), &self) || !self) {
        return false;
    }
    DWORD n = GetModuleFileNameW(self, out, static_cast<DWORD>(cap));
    if (n == 0 || n >= cap) {
        out[0] = L'\0';
        return false;
    }
    wchar_t* slash = wcsrchr(out, L'\\');
    size_t dirLen = slash ? static_cast<size_t>(slash - out + 1) : 0;
    size_t nameLen = wcslen(name);
    if (!dirLen || dirLen + nameLen + 1 > cap) {
        out[0] = L'\0';
        return false;
    }
    memcpy(out + dirLen, name, (nameLen + 1) * sizeof(wchar_t));
    return true;
}

// 0/1, y/n, yes/no, true/false, on/off. -1 = invalido ou ausente.
static int EnvBool(const char* name) {
    char v[16] {};
    DWORD n = GetEnvironmentVariableA(name, v, sizeof(v));
    if (n == 0 || n >= sizeof(v)) {
        return -1;
    }
    static const struct { const char* s; int val; } kValues[] = {
        { "0", 0 }, { "n", 0 }, { "no", 0 }, { "false", 0 }, { "off", 0 },
        { "1", 1 }, { "y", 1 }, { "yes", 1 }, { "true", 1 }, { "on", 1 },
    };
    for (const auto& e : kValues) {
        if (!_stricmp(v, e.s)) {
            return e.val;
        }
    }
    return -1;
}

// Sem arquivo de configuracao: so duas variaveis de ambiente, lidas uma vez.
static BOOL CALLBACK InitConfig(PINIT_ONCE, PVOID, PVOID*) {
    g_logDisabled = (EnvBool("SPIDERFIX_LOG") == 0) ? 1 : 0;
    g_force = (EnvBool("SPIDERFIX_FORCE") > 0) ? 1 : 0;
    return TRUE;
}

static void EnsureConfig() {
    PVOID ctx = nullptr;
    InitOnceExecuteOnce(&g_configOnce, InitConfig, nullptr, &ctx);
}

// Move o log para .old e abre um novo. Se o move falhar (arquivo preso por
// outro processo), para de logar em vez de truncar o conteudo atual.
static void RotateLogLocked() {
    if (g_hLog != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hLog);
        g_hLog = INVALID_HANDLE_VALUE;
    }
    wchar_t oldp[MAX_PATH] = {};
    // Do caminho em cache: sem chamada ao loader com g_logLock preso.
    if (std::swprintf(oldp, MAX_PATH, L"%ls.old", g_logPath) < 0 ||
        !MoveFileExW(g_logPath, oldp, MOVEFILE_REPLACE_EXISTING)) {
        g_logFull = 1;
        return;
    }
    g_hLog = CreateFileW(g_logPath, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_logBytes = 0;
    if (g_hLog == INVALID_HANDLE_VALUE) {
        g_logFull = 1;
    }
}

static void EnsureLogOpenLocked() {
    if (g_hLog != INVALID_HANDLE_VALUE || g_logFull) {
        return;
    }
    if (!g_logPath[0] && !PathNextToSelf(L"spiderfix.log", g_logPath, MAX_PATH)) {
        g_logFull = 1;
        return;
    }
    g_hLog = CreateFileW(g_logPath, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_hLog == INVALID_HANDLE_VALUE) {
        g_logFull = 1;
        return;
    }
    LARGE_INTEGER sz {};
    g_logBytes = GetFileSizeEx(g_hLog, &sz) ? static_cast<ULONGLONG>(sz.QuadPart) : 0;
    if (g_logBytes > kMaxLogBytes) {
        RotateLogLocked(); // Rotacao real: acima de 512KB vai para .old.
    }
}

// Reentrada na mesma thread (ex.: excecao dentro do Log e um handler chamando
// MessageBox, que tambem loga) travaria no SRW nao recursivo: descarta a linha.
static thread_local bool t_inLog = false;

static void Log(const char* msg) {
    EnsureConfig();
    if (g_logDisabled || !msg || t_inLog) {
        return;
    }
    t_inLog = true;
    AcquireSRWLockExclusive(&g_logLock);
    EnsureLogOpenLocked();
    if (!g_logFull && g_hLog != INVALID_HANDLE_VALUE) {
        SYSTEMTIME st {};
        GetLocalTime(&st);
        char line[2048] {};
        int n = std::snprintf(line, sizeof(line), "%02u:%02u:%02u - %s\r\n",
            static_cast<unsigned>(st.wHour), static_cast<unsigned>(st.wMinute),
            static_cast<unsigned>(st.wSecond), msg);
        if (n > 0) {
            size_t len = static_cast<size_t>(n);
            if (len >= sizeof(line)) {
                // Truncado sem quebrar o delimitador de linha.
                line[sizeof(line) - 5] = '.';
                line[sizeof(line) - 4] = '.';
                line[sizeof(line) - 3] = '\r';
                line[sizeof(line) - 2] = '\n';
                line[sizeof(line) - 1] = '\0';
                len = sizeof(line) - 1;
            }
            DWORD written = 0;
            if (WriteFile(g_hLog, line, static_cast<DWORD>(len), &written, nullptr)) {
                g_logBytes += written;
            }
            if (g_logBytes > kMaxLogBytes) {
                RotateLogLocked(); // Ciclica: sessoes longas continuam logando.
            }
        }
    }
    ReleaseSRWLockExclusive(&g_logLock);
    t_inLog = false;
}

// So decrementa com orcamento positivo. Leitura simples antes do atomico:
// depois de esgotado, o caminho quente nao paga operacao com lock.
static bool TakeBudget(LONG* budget) {
    if (*static_cast<volatile LONG*>(budget) <= 0) {
        return false;
    }
    return InterlockedDecrement(budget) >= 0;
}

// Primeira ocorrencia por id (0..127): o jogo consulta a mesma feature dezenas
// de vezes por segundo (ruido que esgotava o orcamento do log).
static LONG64 g_seenFeatures[2] = {};
// Id livre no fim da faixa (D3D12_FEATURE real < 64) para a mensagem de spoof:
// a primeira sai mesmo que a 1a consulta FEATURE_LEVELS nao spoofe.
static constexpr unsigned kLogIdSpoof = 127;

static bool FirstFeatureSeen(unsigned id) {
    if (id >= 128) {
        return TakeBudget(&g_featureLogBudget);
    }
    LONG64 bit = LONG64(1) << (id & 63);
    LONG64* word = &g_seenFeatures[id >> 6];
    if (*static_cast<volatile LONG64*>(word) & bit) {
        return false;
    }
    return (InterlockedOr64(word, bit) & bit) == 0;
}

// PS com ROV cujo PSO depth-only o driver recusou e que funcionou sem PS (tabela
// sem lock, chave de 64 bits, 0 = vazio). Serve ao log (primeira vez de cada PS) e
// ao atalho: o mesmo PS depth-only vai direto sem PS, sem pagar de novo a
// compilacao que o driver recusa. Repeticoes so contam; a cada 100 retries sai
// um resumo.
static constexpr size_t kBadPsSlots = 1024;
static LONG64 g_badPs[kBadPsSlots] = {};
static LONG g_retryCount = 0;

static bool IsKnownBadPs(uint64_t key) {
    if (!key) {
        return false;
    }
    size_t i = static_cast<size_t>(key % kBadPsSlots);
    for (size_t n = 0; n < kBadPsSlots; ++n, i = (i + 1) % kBadPsSlots) {
        LONG64 cur = *static_cast<volatile LONG64*>(&g_badPs[i]);
        if (cur == static_cast<LONG64>(key)) {
            return true;
        }
        if (cur == 0) {
            return false;
        }
    }
    return false;
}

// true = PS novo na tabela. Tabela cheia: sem atalho, log cai no orcamento.
static bool RememberBadPs(uint64_t key) {
    if (!key) {
        return TakeBudget(&g_psoFailureLogBudget);
    }
    LONG64 k = static_cast<LONG64>(key);
    size_t i = static_cast<size_t>(key % kBadPsSlots);
    for (size_t n = 0; n < kBadPsSlots; ++n, i = (i + 1) % kBadPsSlots) {
        LONG64 cur = *static_cast<volatile LONG64*>(&g_badPs[i]);
        if (cur == k) {
            return false;
        }
        if (cur == 0) {
            LONG64 prev = InterlockedCompareExchange64(&g_badPs[i], k, 0);
            if (prev == 0) {
                return true;
            }
            if (prev == k) {
                return false;
            }
        }
    }
    return TakeBudget(&g_psoFailureLogBudget);
}

static void CountRetry() {
    LONG n = InterlockedIncrement(&g_retryCount);
    if (n % 100 == 0) {
        char buf[96] {};
        std::snprintf(buf, sizeof(buf), "Retries de PSO depth-only ate agora: %ld", n);
        Log(buf);
    }
}

static uint64_t Fnv1a64(const void* data, size_t len) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static bool IsDxbc(const unsigned char* b, size_t len) {
    return b && len >= 32 && b[0] == 'D' && b[1] == 'X' && b[2] == 'B' && b[3] == 'C';
}

// Chave de 64 bits do PS (0 = sem PS): containers DXBC/DXIL trazem um digest
// de 16 bytes no offset 4, entao a chave custa O(1) em vez de varrer 25-75KB.
static uint64_t PsKey(const D3D12_SHADER_BYTECODE& ps) {
    const unsigned char* b = static_cast<const unsigned char*>(ps.pShaderBytecode);
    if (!b || !ps.BytecodeLength) {
        return 0;
    }
    uint64_t h = 0;
    static const unsigned char kZero[16] = {};
    if (IsDxbc(b, ps.BytecodeLength) && memcmp(b + 4, kZero, 16) != 0) {
        memcpy(&h, b + 4, sizeof(h)); // DXIL sem validator vem com digest zerado
        // Digest fixo de algum toolchain nao junta shaders de tamanhos diferentes.
        h ^= static_cast<uint64_t>(ps.BytecodeLength) * 0x9E3779B97F4A7C15ull;
    } else {
        h = Fnv1a64(b, ps.BytecodeLength);
    }
    return h ? h : 1;
}

// 1 = PS declara ROV, 0 = nao declara, -1 = sem informacao. Container:
// "DXBC", digest(16), versao(4), tamanho(4), numero de chunks(4), offsets(4 cada);
// chunk = fourcc(4), tamanho(4), dados. O chunk SFI0 traz as flags de recurso
// (UINT64); D3D_SHADER_REQUIRES_ROVS = 0x1000.
static int PsUsesRov(const D3D12_SHADER_BYTECODE& ps) {
    const unsigned char* b = static_cast<const unsigned char*>(ps.pShaderBytecode);
    size_t len = ps.BytecodeLength;
    if (!IsDxbc(b, len)) {
        return -1;
    }
    uint32_t count = 0;
    memcpy(&count, b + 28, 4);
    if (count > (len - 32) / 4) {
        return -1;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t off = 0;
        memcpy(&off, b + 32 + 4 * static_cast<size_t>(i), 4);
        if (off > len || len - off < 16 || memcmp(b + off, "SFI0", 4) != 0) {
            continue;
        }
        uint32_t size = 0;
        memcpy(&size, b + off + 4, 4);
        if (size < 8) {
            return -1;
        }
        uint64_t flags = 0;
        memcpy(&flags, b + off + 8, 8);
        return (flags & 0x1000) ? 1 : 0;
    }
    return -1;
}

// Classe do PS para o log do retry. shortcut: o retry vale para qualquer PS
// recusado, porque devolver o erro trava o device; se os logs mostrarem que
// so PS com ROV sao recusados, restringir o retry a ROV=sim/sem SFI0.
static const char* RovLabel(const D3D12_SHADER_BYTECODE& ps) {
    int rov = PsUsesRov(ps);
    return rov > 0 ? "sim" : (rov == 0 ? "nao" : "sem SFI0");
}

// Microssegundos desde t0 (QueryPerformanceCounter).
static long long ElapsedUs(LARGE_INTEGER t0) {
    LARGE_INTEGER t1 {};
    LARGE_INTEGER f {};
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    return f.QuadPart ? (t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart : 0;
}

// Copia do stream sem PS: pilha ate 4KB (stream valido maximo ~1,1KB), heap acima.
struct StreamCopy {
    alignas(8) unsigned char stack[4096];
    unsigned char* p;
    void* heap;
    SIZE_T cap;
    explicit StreamCopy(SIZE_T need) : p(stack), heap(nullptr), cap(sizeof(stack)) {
        if (need > sizeof(stack)) {
            heap = HeapAlloc(GetProcessHeap(), 0, need);
            p = static_cast<unsigned char*>(heap);
            cap = heap ? need : 0;
        }
    }
    ~StreamCopy() {
        if (heap) {
            HeapFree(GetProcessHeap(), 0, heap);
        }
    }
    StreamCopy(const StreamCopy&) = delete;
    StreamCopy& operator=(const StreamCopy&) = delete;
};

static void LogStreamCopyFailed(SIZE_T size) {
    static LONG s_once = 0;
    if (InterlockedCompareExchange(&s_once, 1, 0) == 0) {
        char buf[128] {};
        std::snprintf(buf, sizeof(buf), "Stream PSO sem copia para retry (size=%zu): retry ignorado",
            static_cast<size_t>(size));
        Log(buf);
    }
}

static bool ContainsInsensitiveW(const wchar_t* text, const wchar_t* needle) {
    if (!text || !needle || !*needle) {
        return false;
    }
    size_t nLen = wcslen(needle);
    for (const wchar_t* p = text; *p; ++p) {
        size_t i = 0;
        for (; i < nLen && p[i]; ++i) {
            if (towlower(p[i]) != towlower(needle[i])) {
                break;
            }
        }
        if (i == nLen) {
            return true;
        }
    }
    return false;
}

template<size_t N>
static bool AnyW(LPCWSTR text, const wchar_t* const (&words)[N]) {
    for (const wchar_t* w : words) {
        if (ContainsInsensitiveW(text, w)) {
            return true;
        }
    }
    return false;
}

// O aviso de GPU do jogo sai na inicializacao: fora desta janela (contada a
// partir do patch da IAT, feito no primeiro D3D12CreateDevice) nada e suprimido.
static constexpr ULONGLONG kSuppressWindowMs = 3 * 60 * 1000;
static ULONGLONG g_msgboxPatchTick = 0;

// Suprime so o que parece aviso de requisito/compatibilidade de GPU e nao
// parece erro real (crash, device removed/hung, falta de memoria/VRAM): esses
// precisam aparecer.
static bool IsGpuCompatibilityWarning(LPCWSTR text, LPCWSTR caption) {
    static const wchar_t* const kGpu[] = {
        L"gpu", L"video", L"graphics", L"grafico", L"placa", L"driver", L"directx",
    };
    static const wchar_t* const kWarn[] = {
        L"compat", L"minimum", L"minimo", L"requisitos", L"suport", L"obsoleto",
    };
    static const wchar_t* const kRealError[] = {
        L"crash", L"removed", L"hung", L"lost", L"reset", L"0x887a", L"dxgi_error",
        L"memory", L"memoria", L"vram", L"out of",
    };
    if (GetTickCount64() - g_msgboxPatchTick > kSuppressWindowMs) {
        return false;
    }
    if (AnyW(text, kRealError) || AnyW(caption, kRealError)) {
        return false;
    }
    return (text && AnyW(text, kGpu) && AnyW(text, kWarn)) ||
        (caption && AnyW(caption, kGpu) && AnyW(caption, kWarn));
}

// Devolve o botao que o jogo espera para cada tipo: MB_YESNO espera IDYES/IDNO,
// e IDOK (1) cairia no ramo errado.
static int SuppressedResult(UINT type) {
    switch (type & 0xFu) { // MB_TYPEMASK
    case MB_YESNO:
    case MB_YESNOCANCEL:
        return IDYES;
    case MB_RETRYCANCEL:
        return IDRETRY;
    case MB_ABORTRETRYIGNORE:
        return IDIGNORE;
    case MB_CANCELTRYCONTINUE:
        return IDCONTINUE;
    default:
        return IDOK;
    }
}

// Decide e registra no log toda MessageBox que passa pelo hook (texto inteiro),
// suprimida ou nao: base para ajustar a heuristica por relato de usuario.
static bool ShouldSuppress(LPCWSTR text, LPCWSTR caption, UINT type) {
    bool suppress = IsGpuCompatibilityWarning(text, caption);
    char t[1200] {};
    char c[256] {};
    if (text) {
        WideCharToMultiByte(CP_UTF8, 0, text, -1, t, static_cast<int>(sizeof(t) - 1), nullptr, nullptr);
    }
    if (caption) {
        WideCharToMultiByte(CP_UTF8, 0, caption, -1, c, static_cast<int>(sizeof(c) - 1), nullptr, nullptr);
    }
    char buf[1600] {};
    std::snprintf(buf, sizeof(buf), "%s (type=0x%X) [%s]: %s",
        suppress ? "Aviso GPU suprimido" : "MessageBox repassado",
        static_cast<unsigned>(type), c, text ? t : "(null)");
    Log(buf);
    return suppress;
}

// Copia ANSI -> UTF-16 (CP_ACP) para uma unica checagem nas versoes A.
struct WideCopy {
    wchar_t buf[1024];
    const wchar_t* p;
    explicit WideCopy(LPCSTR s) : buf{}, p(nullptr) {
        if (s) {
            MultiByteToWideChar(CP_ACP, 0, s, -1, buf, static_cast<int>(sizeof(buf) / sizeof(buf[0]) - 1));
            p = buf;
        }
    }
};

extern "C" int WINAPI HookedMessageBoxA(HWND hwnd, LPCSTR text, LPCSTR caption, UINT type) {
    return (ShouldSuppress(WideCopy(text).p, WideCopy(caption).p, type) || !g_originalMessageBoxA) ?
        SuppressedResult(type) : g_originalMessageBoxA(hwnd, text, caption, type);
}

extern "C" int WINAPI HookedMessageBoxW(HWND hwnd, LPCWSTR text, LPCWSTR caption, UINT type) {
    return (ShouldSuppress(text, caption, type) || !g_originalMessageBoxW) ?
        SuppressedResult(type) : g_originalMessageBoxW(hwnd, text, caption, type);
}

extern "C" int WINAPI HookedMessageBoxExA(HWND hwnd, LPCSTR text, LPCSTR caption, UINT type, WORD lang) {
    return (ShouldSuppress(WideCopy(text).p, WideCopy(caption).p, type) || !g_originalMessageBoxExA) ?
        SuppressedResult(type) : g_originalMessageBoxExA(hwnd, text, caption, type, lang);
}

extern "C" int WINAPI HookedMessageBoxExW(HWND hwnd, LPCWSTR text, LPCWSTR caption, UINT type, WORD lang) {
    return (ShouldSuppress(text, caption, type) || !g_originalMessageBoxExW) ?
        SuppressedResult(type) : g_originalMessageBoxExW(hwnd, text, caption, type, lang);
}

// Protecao para escrever um ponteiro em IAT ou vtable: preserva EXECUTE se a
// pagina divide codigo (exe empacotado), senao outra thread ali daria AV.
static DWORD WritableProtect(const void* address) {
    MEMORY_BASIC_INFORMATION mbi {};
    if (VirtualQuery(address, &mbi, sizeof(mbi)) >= sizeof(mbi) &&
        (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
        return PAGE_EXECUTE_READWRITE;
    }
    return PAGE_READWRITE;
}

static bool PatchImport(const char* moduleName, const char* functionName, void* hook, void** original) {
    HMODULE exe = GetModuleHandleA(nullptr);
    if (!exe) {
        return false;
    }

    auto* base = reinterpret_cast<unsigned char*>(exe);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }

    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }

    const IMAGE_DATA_DIRECTORY& importDir =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!importDir.VirtualAddress) {
        return false;
    }

    auto* importDesc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + importDir.VirtualAddress);
    for (; importDesc->Name; ++importDesc) {
        const char* importedModule = reinterpret_cast<const char*>(base + importDesc->Name);
        if (_stricmp(importedModule, moduleName) != 0) {
            continue;
        }

        if (!importDesc->OriginalFirstThunk) {
            continue; // Sem tabela de nomes: FirstThunk ja tem enderecos (item 14).
        }
        auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + importDesc->FirstThunk);
        auto* originalThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(
            base + importDesc->OriginalFirstThunk);

        for (; thunk->u1.Function; ++thunk, ++originalThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(originalThunk->u1.Ordinal)) {
                continue;
            }

            auto* importByName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
                base + originalThunk->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(importByName->Name), functionName) != 0) {
                continue;
            }

            DWORD oldProtect = 0;
            if (!VirtualProtect(&thunk->u1.Function, sizeof(thunk->u1.Function),
                    WritableProtect(&thunk->u1.Function), &oldProtect)) {
                return false;
            }

            if (original && !*original) {
                *original = reinterpret_cast<void*>(thunk->u1.Function);
            }
            bool already = thunk->u1.Function == reinterpret_cast<ULONG_PTR>(hook);
            if (!already) {
                thunk->u1.Function = reinterpret_cast<ULONG_PTR>(hook);
            }
            DWORD ignored = 0;
            VirtualProtect(&thunk->u1.Function, sizeof(thunk->u1.Function), oldProtect, &ignored);

            if (!already) {
                char buf[256] {};
                std::snprintf(buf, sizeof(buf), "IAT patch aplicado: %s!%s", moduleName, functionName);
                Log(buf);
            }
            return true;
        }
    }

    return false;
}

static BOOL CALLBACK InitMsgboxPatch(PINIT_ONCE, PVOID, PVOID*) {
    g_msgboxPatchTick = GetTickCount64();
    // IAT primeiro: o original passa a ser o que estava la, inclusive o hook de
    // outra ferramenta (overlay, mod), que continua sendo chamado.
    // user32 direto ou via API-set (exe linkado contra OneCore/umbrella libs).
    static const char* const kModules[] = {
        "user32.dll",
        "ext-ms-win-ntuser-dialogbox-l1-1-0.dll",
        "ext-ms-win-ntuser-dialogbox-l1-1-1.dll",
    };
    struct MbHook { const char* name; void* hook; void** original; };
    const MbHook kHooks[] = {
        { "MessageBoxA", reinterpret_cast<void*>(&HookedMessageBoxA),
            reinterpret_cast<void**>(&g_originalMessageBoxA) },
        { "MessageBoxW", reinterpret_cast<void*>(&HookedMessageBoxW),
            reinterpret_cast<void**>(&g_originalMessageBoxW) },
        { "MessageBoxExA", reinterpret_cast<void*>(&HookedMessageBoxExA),
            reinterpret_cast<void**>(&g_originalMessageBoxExA) },
        { "MessageBoxExW", reinterpret_cast<void*>(&HookedMessageBoxExW),
            reinterpret_cast<void**>(&g_originalMessageBoxExW) },
    };
    for (const char* mod : kModules) {
        for (const MbHook& h : kHooks) {
            PatchImport(mod, h.name, h.hook, h.original);
        }
    }

    // Import ausente na IAT: o original vem direto do user32.
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) {
        user32 = LoadLibraryW(L"user32.dll");
    }
    if (user32) {
        for (const MbHook& h : kHooks) {
            if (!*h.original) {
                *h.original = reinterpret_cast<void*>(GetProcAddress(user32, h.name));
            }
        }
    }
    return TRUE;
}

static void EnsureMsgboxPatch() {
    PVOID ctx = nullptr;
    InitOnceExecuteOnce(&g_msgboxOnce, InitMsgboxPatch, nullptr, &ctx);
}

static const char* FeatureLevelName(D3D_FEATURE_LEVEL level) {
    switch (level) {
    case D3D_FEATURE_LEVEL_12_2: return "12_2";
    case D3D_FEATURE_LEVEL_12_1: return "12_1";
    case D3D_FEATURE_LEVEL_12_0: return "12_0";
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    default: return "unknown";
    }
}

static BOOL CALLBACK InitOriginalD3D12(PINIT_ONCE, PVOID, PVOID*) {
    // Sem std::string aqui: excecao atraves de callback C e indefinida.
    // Path absoluto: nome puro devolveria a propria proxy ja carregada (recursao).
    WCHAR sys[MAX_PATH] = {};
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return FALSE;
    }
    WCHAR full[MAX_PATH] = {};
    if (std::swprintf(full, MAX_PATH, L"%ls\\d3d12.dll", sys) < 0) {
        return FALSE;
    }
    g_originalD3D12 = LoadLibraryExW(full, nullptr, 0);
    if (!g_originalD3D12) {
        return FALSE;
    }

    g_originalD3D12CreateDevice = reinterpret_cast<D3D12CreateDevice_t>(
        GetProcAddress(g_originalD3D12, "D3D12CreateDevice"));
    if (!g_originalD3D12CreateDevice) {
        FreeLibrary(g_originalD3D12);
        g_originalD3D12 = nullptr;
        return FALSE;
    }

    // Repasse resolvido uma vez: stubs ASM viram so jmp (sem GetProcAddress por chamada).
    for (size_t i = 0; i < kProcCount - 1; ++i) {
        FARPROC p = GetProcAddress(g_originalD3D12, kProcNames[i]);
        g_procs[i] = p ? reinterpret_cast<void*>(p) : ProcFallback(i);
    }
    FARPROC ord99 = GetProcAddress(g_originalD3D12,
        reinterpret_cast<LPCSTR>(static_cast<ULONG_PTR>(99)));
    g_procs[kProcCount - 1] = ord99 ? reinterpret_cast<void*>(ord99)
                                    : ProcFallback(kProcCount - 1);
    return TRUE;
}

static bool LoadOriginalD3D12() {
    PVOID ctx = nullptr;
    if (!InitOnceExecuteOnce(&g_d3d12InitOnce, InitOriginalD3D12, nullptr, &ctx)) {
        Log("LoadLibraryExW falhou para d3d12.dll original");
        return false;
    }
    if (!g_originalD3D12CreateDevice) {
        Log("GetProcAddress falhou para D3D12CreateDevice original");
        return false;
    }
    return true;
}

// Slow path dos stubs ASM (jogo chamou export antes de D3D12CreateDevice):
// garante g_procs sem entradas nulas. Se a DLL original nao carregar, cada
// slot vazio recebe o fallback do seu tipo (E_NOTIMPL p/ HRESULT, nunca S_OK).
extern "C" void SpiderFixEnsureProcs() {
    if (LoadOriginalD3D12()) {
        return;
    }
    for (size_t i = 0; i < kProcCount; ++i) {
        InterlockedCompareExchangePointer(&g_procs[i], ProcFallback(i), nullptr);
    }
}

// Sonda o adaptador que o jogo pediu (nao o padrao: notebook hibrido tem
// iGPU e dGPU com niveis diferentes). ppDevice nulo nao cria device: S_FALSE
// = suporta 12_1. Falha de sonda assume fix (comportamento seguro).
// Resultado guardado por LUID (nullptr = adaptador padrao): a sonda roda uma
// vez por adaptador, nao a cada D3D12CreateDevice.
struct AdapterProbe {
    bool isDefault;
    LUID luid;
    bool needsFix;
};
static AdapterProbe g_probes[8] = {};
static size_t g_probeCount = 0;
static SRWLOCK g_probeLock = SRWLOCK_INIT;

static bool AdapterNeedsFix(IUnknown* pAdapter) {
    AdapterProbe key {};
    key.isDefault = (pAdapter == nullptr);
    bool keyed = key.isDefault;
    if (pAdapter) {
        IDXGIAdapter* dxgi = nullptr;
        DXGI_ADAPTER_DESC desc {};
        if (SUCCEEDED(pAdapter->QueryInterface(__uuidof(IDXGIAdapter),
                reinterpret_cast<void**>(&dxgi))) && dxgi) {
            if (SUCCEEDED(dxgi->GetDesc(&desc))) {
                key.luid = desc.AdapterLuid;
                keyed = true;
            }
            dxgi->Release();
        }
    }
    if (keyed) {
        AcquireSRWLockShared(&g_probeLock);
        for (size_t i = 0; i < g_probeCount; ++i) {
            const AdapterProbe& p = g_probes[i];
            if (p.isDefault == key.isDefault && p.luid.LowPart == key.luid.LowPart &&
                p.luid.HighPart == key.luid.HighPart) {
                bool r = p.needsFix;
                ReleaseSRWLockShared(&g_probeLock);
                return r;
            }
        }
        ReleaseSRWLockShared(&g_probeLock);
    }
    HRESULT hr = g_originalD3D12CreateDevice(pAdapter, D3D_FEATURE_LEVEL_12_1,
        __uuidof(ID3D12Device), nullptr);
    key.needsFix = FAILED(hr);
    // So guarda resposta definitiva; falha transitoria (memoria, device
    // removido) assume fix agora e sonda de novo na proxima chamada.
    bool definitive = SUCCEEDED(hr) || hr == static_cast<HRESULT>(DXGI_ERROR_UNSUPPORTED) ||
        hr == E_INVALIDARG;
    if (keyed && definitive) {
        AcquireSRWLockExclusive(&g_probeLock);
        if (g_probeCount < sizeof(g_probes) / sizeof(g_probes[0])) {
            g_probes[g_probeCount++] = key;
        }
        ReleaseSRWLockExclusive(&g_probeLock);
    }
    return key.needsFix;
}

// Copia os originais da vtable do proprio objeto, sem lock (ver g_vhooks).
// Vtable desconhecida (outro hooker trocou o ponteiro de vtable do objeto por
// uma copia com os nossos ponteiros, as vezes trocando tambem alguns slots):
// usa a registrada que mais divide os slots de ID3D12Device que nao hookamos
// (0..43 menos 10 e 13), se dividir a maioria. Com uma so entrada usa ela;
// sem maioria entre varias devolve vazio (E_FAIL) em vez de chamar o driver errado.
static VtableHook LookupOriginals(const void* self) {
    VtableHook found {};
    if (!self) {
        return found;
    }
    void* vt = *reinterpret_cast<void* const*>(self);
    size_t n = g_vhookCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (g_vhooks[i].vtable == vt) {
            return g_vhooks[i];
        }
    }
    static constexpr size_t kDeviceSlots = 44; // ID3D12Device: slots 0..43
    static constexpr size_t kCompared = kDeviceSlots - 2;
    void* const* cvt = static_cast<void* const*>(vt);
    size_t best = 0;
    size_t bestScore = 0;
    for (size_t i = 0; i < n; ++i) {
        void* const* rvt = static_cast<void* const*>(g_vhooks[i].vtable);
        size_t score = 0;
        for (size_t s = 0; s < kDeviceSlots; ++s) {
            if (s != kCreateGraphicsPipelineStateVtableIndex && s != kCheckFeatureSupportVtableIndex &&
                rvt[s] == cvt[s]) {
                ++score;
            }
        }
        if (score > bestScore) {
            best = i;
            bestScore = score;
        }
    }
    if (n == 1 || (n > 1 && bestScore * 2 > kCompared)) {
        found = g_vhooks[best];
    }
    static LONG s_warned = 0;
    if (n > 0 && InterlockedCompareExchange(&s_warned, 1, 0) == 0) {
        Log(found.vtable ?
            "Vtable desconhecida (outro hook trocou a tabela?): usando originais registrados" :
            "Vtable desconhecida sem correspondencia entre varios drivers: chamada recusada");
    }
    return found;
}

static HRESULT STDMETHODCALLTYPE HookedCheckFeatureSupport(
    ID3D12Device* self,
    D3D12_FEATURE feature,
    void* pFeatureSupportData,
    UINT featureSupportDataSize
) {
    CheckFeatureSupport_t original = LookupOriginals(self).check;
    if (!original) {
        return E_FAIL;
    }

    HRESULT hr = original(self, feature, pFeatureSupportData, featureSupportDataSize);

    // Uma linha por feature em qualquer nivel: no nivel 2 logar toda chamada
    // serializava as threads no log (picos de ms medidos em FORMAT_SUPPORT).
    if (FirstFeatureSeen(static_cast<unsigned>(feature))) {
        char buf[256] {};
        std::snprintf(
            buf,
            sizeof(buf),
            "CheckFeatureSupport feature=%u: HRESULT 0x%08lX",
            static_cast<unsigned>(feature),
            static_cast<unsigned long>(hr)
        );
        Log(buf);
    }

    if (feature != D3D12_FEATURE_FEATURE_LEVELS || !pFeatureSupportData ||
        featureSupportDataSize < sizeof(D3D12_FEATURE_DATA_FEATURE_LEVELS)) {
        return hr;
    }
    auto* levels = reinterpret_cast<D3D12_FEATURE_DATA_FEATURE_LEVELS*>(pFeatureSupportData);
    if (!levels->pFeatureLevelsRequested || levels->NumFeatureLevels == 0) {
        return hr; // Erro do chamador: nao inventa dado.
    }
    if (SUCCEEDED(hr) && levels->MaxSupportedFeatureLevel >= D3D_FEATURE_LEVEL_12_0) {
        return hr; // Nativo ja serve: nao rebaixa 12_1/12_2.
    }
    if (FAILED(hr) && hr != static_cast<HRESULT>(DXGI_ERROR_UNSUPPORTED)) {
        return hr;
    }
    bool wants12_0 = false;
    D3D_FEATURE_LEVEL maxRequested = static_cast<D3D_FEATURE_LEVEL>(0);
    for (UINT i = 0; i < levels->NumFeatureLevels; ++i) {
        D3D_FEATURE_LEVEL lv = levels->pFeatureLevelsRequested[i];
        if (lv == D3D_FEATURE_LEVEL_12_0) {
            wants12_0 = true;
        }
        if (lv > maxRequested) {
            maxRequested = lv;
        }
    }
    // So a pergunta "tem 12_1?" sem 12_0 na lista ganha 12_0 como resposta, e so
    // se o hardware chega mesmo a 12_0. Com 12_0 na lista o driver ja diz a
    // verdade; GPU abaixo de 12_0 nunca e anunciada como 12_0.
    if (wants12_0 || maxRequested != D3D_FEATURE_LEVEL_12_1) {
        return hr;
    }
    D3D_FEATURE_LEVEL level12_0 = D3D_FEATURE_LEVEL_12_0;
    D3D12_FEATURE_DATA_FEATURE_LEVELS real { 1, &level12_0, static_cast<D3D_FEATURE_LEVEL>(0) };
    if (FAILED(original(self, D3D12_FEATURE_FEATURE_LEVELS, &real, static_cast<UINT>(sizeof(real)))) ||
        real.MaxSupportedFeatureLevel != D3D_FEATURE_LEVEL_12_0) {
        return hr;
    }
    levels->MaxSupportedFeatureLevel = D3D_FEATURE_LEVEL_12_0;
    if (FirstFeatureSeen(kLogIdSpoof)) {
        Log("Spoof: consulta de 12_1 respondida com 12_0 (nivel real do hardware)");
    }
    return S_OK;
}

static const char* TopologyTypeName(D3D12_PRIMITIVE_TOPOLOGY_TYPE type) {
    switch (type) {
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED: return "UNDEFINED";
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT: return "POINT";
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE: return "LINE";
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE: return "TRIANGLE";
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH: return "PATCH";
    default: return "unknown";
    }
}

// ---- Stream desc (ID3D12Device2::CreatePipelineState, vtable 47) ----
template<typename T> static size_t StreamDataOff() {
    return (4 + alignof(T) - 1) & ~(alignof(T) - 1);
}
template<typename T> static size_t StreamTotal() {
    return (StreamDataOff<T>() + sizeof(T) + 7) & ~size_t(7);
}

template<typename T> static bool StreamSub(size_t* stride, size_t* dataOff) {
    *stride = StreamTotal<T>();
    *dataOff = StreamDataOff<T>();
    return true;
}

static bool StreamStride(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t,
    size_t* stride, size_t* dataOff) {
    switch (t) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
        return StreamSub<ID3D12RootSignature*>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
        return StreamSub<D3D12_SHADER_BYTECODE>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
        return StreamSub<D3D12_STREAM_OUTPUT_DESC>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
        return StreamSub<D3D12_BLEND_DESC>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        return StreamSub<UINT>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
        return StreamSub<D3D12_RASTERIZER_DESC>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
        return StreamSub<D3D12_DEPTH_STENCIL_DESC>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
        return StreamSub<D3D12_INPUT_LAYOUT_DESC>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
        return StreamSub<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        return StreamSub<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
        return StreamSub<D3D12_RT_FORMAT_ARRAY>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
        return StreamSub<DXGI_FORMAT>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
        return StreamSub<DXGI_SAMPLE_DESC>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
        return StreamSub<D3D12_CACHED_PIPELINE_STATE>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
        return StreamSub<D3D12_PIPELINE_STATE_FLAGS>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
        return StreamSub<D3D12_DEPTH_STENCIL_DESC1>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
        return StreamSub<D3D12_VIEW_INSTANCING_DESC>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:
        return StreamSub<D3D12_DEPTH_STENCIL_DESC2>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:
        return StreamSub<D3D12_RASTERIZER_DESC1>(stride, dataOff);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:
        return StreamSub<D3D12_RASTERIZER_DESC2>(stride, dataOff);
    default:
        return false;
    }
}

// Varredura fail-closed: qualquer layout fora do esperado aborta o retry.
// Devolve o PS so se o stream e valido e depth-only com PS; senao nullptr.
static const D3D12_SHADER_BYTECODE* ScanStream(const void* stream, SIZE_T size) {
    if (!stream || size < 8 || size > 65536) {
        return nullptr;
    }
    const unsigned char* p = static_cast<const unsigned char*>(stream);
    const unsigned char* end = p + size;
    unsigned rtvCount = 0; // Sem subobjeto de RT o runtime usa o padrao: zero render targets.
    DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
    const D3D12_SHADER_BYTECODE* ps = nullptr;
    while (p + 8 <= end) {
        int ti = 0;
        memcpy(&ti, p, 4);
        if (ti < 0 || ti >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MAX_VALID) {
            return nullptr;
        }
        auto type = static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(ti);
        size_t stride = 0;
        size_t dataOff = 0;
        if (!StreamStride(type, &stride, &dataOff) || !stride || p + stride > end) {
            return nullptr;
        }
        const unsigned char* data = p + dataOff;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) {
            ps = reinterpret_cast<const D3D12_SHADER_BYTECODE*>(data);
        } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
            auto* arr = reinterpret_cast<const D3D12_RT_FORMAT_ARRAY*>(data);
            rtvCount = arr->NumRenderTargets; // O runtime usa a contagem, nao os formatos.
        } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
            memcpy(&dsv, data, sizeof(dsv));
        }
        p += stride;
    }
    if (p != end) {
        return nullptr;
    }
    return (rtvCount == 0 && dsv != DXGI_FORMAT_UNKNOWN &&
        ps && ps->pShaderBytecode && ps->BytecodeLength > 0) ? ps : nullptr;
}

// Recopia o stream sem o subobjeto PS. Devolve false se nao couber ou falhar.
static bool BuildStreamWithoutPs(const void* stream, SIZE_T size,
    unsigned char* out, SIZE_T outCap, SIZE_T* outSize) {
    const unsigned char* p = static_cast<const unsigned char*>(stream);
    const unsigned char* end = p + size;
    SIZE_T used = 0;
    while (p + 8 <= end) {
        int ti = 0;
        memcpy(&ti, p, 4);
        auto type = static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(ti);
        size_t stride = 0;
        size_t dataOff = 0;
        (void)dataOff;
        if (!StreamStride(type, &stride, &dataOff) || !stride || p + stride > end) {
            return false;
        }
        if (type != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) {
            if (used + stride > outCap) {
                return false;
            }
            memcpy(out + used, p, stride);
            used += stride;
        }
        p += stride;
    }
    if (p != end) {
        return false;
    }
    *outSize = used;
    return true;
}

// Chama create com o stream sem o subobjeto PS. false = sem copia (create nao
// foi chamado).
template<typename Create>
static bool CallWithoutPs(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, Create create, HRESULT* out) {
    StreamCopy buf(desc->SizeInBytes);
    SIZE_T outSize = 0;
    if (!buf.cap || !BuildStreamWithoutPs(desc->pPipelineStateSubobjectStream,
            desc->SizeInBytes, buf.p, buf.cap, &outSize)) {
        LogStreamCopyFailed(desc->SizeInBytes);
        return false;
    }
    D3D12_PIPELINE_STATE_STREAM_DESC patched = *desc;
    patched.pPipelineStateSubobjectStream = buf.p;
    patched.SizeInBytes = outSize;
    *out = create(&patched);
    return true;
}

// Retry que funcionou em PS com ROV marca o PS como recusado (atalho) e loga so
// a primeira vez de cada PS. Sem ROV declarado a recusa pode nao ser do PS:
// lembrar tiraria o shader para sempre. Esses e os retries que falharam logam
// dentro do orcamento comum.
static bool ShouldLogRetry(HRESULT retryHr, uint64_t psKey, const D3D12_SHADER_BYTECODE& ps) {
    return (SUCCEEDED(retryHr) && PsUsesRov(ps) > 0) ?
        RememberBadPs(psKey) : TakeBudget(&g_psoFailureLogBudget);
}

// Retry de biblioteca: so loga se o retry mudou o resultado. Dedupe
// compartilhado com CreateGraphicsPipelineState: o mesmo PS ja logado la nao
// repete aqui.
static void LogLibRetry(const char* fn, HRESULT hr, HRESULT retryHr, const D3D12_SHADER_BYTECODE& ps) {
    if (retryHr != hr) {
        CountRetry();
        if (ShouldLogRetry(retryHr, PsKey(ps), ps)) {
            char buf[256] {};
            std::snprintf(buf, sizeof(buf),
                "Library %s retry without PS: original 0x%08lX retry 0x%08lX",
                fn,
                static_cast<unsigned long>(hr),
                static_cast<unsigned long>(retryHr));
            Log(buf);
        }
    }
}

static HRESULT STDMETHODCALLTYPE HookedCreateGraphicsPipelineState(
    ID3D12Device* self,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
    REFIID riid,
    void** ppPipelineState
) {
    CreateGraphicsPipelineState_t original = LookupOriginals(self).pso;
    if (!original) {
        return E_FAIL;
    }

    bool depthOnlyPs = desc && desc->NumRenderTargets == 0 &&
        desc->DSVFormat != DXGI_FORMAT_UNKNOWN &&
        desc->PS.pShaderBytecode && desc->PS.BytecodeLength > 0;
    uint64_t psKey = depthOnlyPs ? PsKey(desc->PS) : 0;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC patchedDesc {};
    if (depthOnlyPs) {
        patchedDesc = *desc;
        patchedDesc.PS = {};
    }
    // PS que o driver ja recusou em PSO depth-only: direto sem PS, sem pagar a
    // compilacao condenada. Se falhar, segue o caminho normal.
    if (depthOnlyPs && IsKnownBadPs(psKey)) {
        HRESULT fastHr = original(self, &patchedDesc, riid, ppPipelineState);
        if (SUCCEEDED(fastHr)) {
            CountRetry();
            return fastHr;
        }
    }

    LARGE_INTEGER t0 {};
    QueryPerformanceCounter(&t0);
    HRESULT hr = original(self, desc, riid, ppPipelineState);
    // Retry depth-only sem PS mantem jogo vivo (sem ele: E_INVALIDARG ->
    // device hung 0x887A0006).
    if (hr == E_INVALIDARG && depthOnlyPs) {
        long long failedUs = ElapsedUs(t0);
        HRESULT retryHr = original(self, &patchedDesc, riid, ppPipelineState);
        CountRetry();
        if (ShouldLogRetry(retryHr, psKey, desc->PS)) {
            char retryBuf[256] {};
            std::snprintf(
                retryBuf,
                sizeof(retryBuf),
                "Depth-only PSO retry without PS: original 0x%08lX (recusa levou %lld us) retry 0x%08lX ROV=%s",
                static_cast<unsigned long>(hr),
                failedUs,
                static_cast<unsigned long>(retryHr),
                RovLabel(desc->PS));
            Log(retryBuf);
            char descBuf[512] {};
            std::snprintf(
                descBuf,
                sizeof(descBuf),
                "Retried PSO topo=%s RTVs=%u DSV=0x%X Sample=%u/%u IBStrip=0x%X VS=%zu PS=%zu(hash 0x%016llX) DS=%zu HS=%zu GS=%zu",
                TopologyTypeName(desc->PrimitiveTopologyType),
                static_cast<unsigned>(desc->NumRenderTargets),
                static_cast<unsigned>(desc->DSVFormat),
                static_cast<unsigned>(desc->SampleDesc.Count),
                static_cast<unsigned>(desc->SampleDesc.Quality),
                static_cast<unsigned>(desc->IBStripCutValue),
                desc->VS.BytecodeLength,
                desc->PS.BytecodeLength,
                static_cast<unsigned long long>(psKey),
                desc->DS.BytecodeLength,
                desc->HS.BytecodeLength,
                desc->GS.BytecodeLength);
            Log(descBuf);
        }

        if (SUCCEEDED(retryHr)) {
            return retryHr;
        }
    }

    if (FAILED(hr) && TakeBudget(&g_psoFailureLogBudget)) {
        char buf[512] {};
        if (desc) {
            std::snprintf(
                buf,
                sizeof(buf),
                "CreateGraphicsPipelineState failed 0x%08lX topo=%s RTVs=%u DSV=0x%X Sample=%u/%u IBStrip=0x%X VS=%zu PS=%zu DS=%zu HS=%zu GS=%zu BlendAlpha=%u Depth=%u Stencil=%u Conservative=%u",
                static_cast<unsigned long>(hr),
                TopologyTypeName(desc->PrimitiveTopologyType),
                static_cast<unsigned>(desc->NumRenderTargets),
                static_cast<unsigned>(desc->DSVFormat),
                static_cast<unsigned>(desc->SampleDesc.Count),
                static_cast<unsigned>(desc->SampleDesc.Quality),
                static_cast<unsigned>(desc->IBStripCutValue),
                desc->VS.BytecodeLength,
                desc->PS.BytecodeLength,
                desc->DS.BytecodeLength,
                desc->HS.BytecodeLength,
                desc->GS.BytecodeLength,
                static_cast<unsigned>(desc->BlendState.AlphaToCoverageEnable),
                static_cast<unsigned>(desc->DepthStencilState.DepthEnable),
                static_cast<unsigned>(desc->DepthStencilState.StencilEnable),
                static_cast<unsigned>(desc->RasterizerState.ConservativeRaster));
        } else {
            std::snprintf(
                buf,
                sizeof(buf),
                "CreateGraphicsPipelineState failed 0x%08lX with null desc",
                static_cast<unsigned long>(hr));
        }
        Log(buf);
    }

    return hr;
}

static HRESULT STDMETHODCALLTYPE HookedCreatePipelineStateStream(
    ID3D12Device2* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
    REFIID riid,
    void** ppPipelineState
) {
    CreatePipelineState_t original = LookupOriginals(self).psoStream;
    if (!original) {
        return E_FAIL;
    }
    auto create = [&](const D3D12_PIPELINE_STATE_STREAM_DESC* d) {
        return original(self, d, riid, ppPipelineState);
    };

    const D3D12_SHADER_BYTECODE* ps = desc ?
        ScanStream(desc->pPipelineStateSubobjectStream, desc->SizeInBytes) : nullptr;
    uint64_t psKey = ps ? PsKey(*ps) : 0;
    // Mesmo atalho do caminho nao-stream para PS ja recusado.
    HRESULT fastHr = E_FAIL;
    if (ps && IsKnownBadPs(psKey) && CallWithoutPs(desc, create, &fastHr) &&
        SUCCEEDED(fastHr)) {
        CountRetry();
        return fastHr;
    }

    LARGE_INTEGER t0 {};
    QueryPerformanceCounter(&t0);
    HRESULT hr = create(desc);
    if (hr == E_INVALIDARG && ps) {
        long long failedUs = ElapsedUs(t0);
        HRESULT retryHr = hr;
        if (CallWithoutPs(desc, create, &retryHr)) {
            CountRetry();
            if (ShouldLogRetry(retryHr, psKey, *ps)) {
                char retryBuf[256] {};
                std::snprintf(retryBuf, sizeof(retryBuf),
                    "Stream PSO retry without PS: original 0x%08lX (recusa levou %lld us) retry 0x%08lX PS=%zu(hash 0x%016llX) ROV=%s",
                    static_cast<unsigned long>(hr),
                    failedUs,
                    static_cast<unsigned long>(retryHr),
                    ps->BytecodeLength,
                    static_cast<unsigned long long>(psKey),
                    RovLabel(*ps));
                Log(retryBuf);
            }
            if (SUCCEEDED(retryHr)) {
                return retryHr;
            }
        }
    }
    if (FAILED(hr) && TakeBudget(&g_psoFailureLogBudget)) {
        char buf[256] {};
        std::snprintf(buf, sizeof(buf),
            "CreatePipelineState(stream) failed 0x%08lX size=%zu",
            static_cast<unsigned long>(hr),
            desc ? static_cast<size_t>(desc->SizeInBytes) : 0);
        Log(buf);
    }
    return hr;
}

// Wrapper de ID3D12PipelineLibrary1: repassa tudo, retenta LoadGraphicsPipeline
// e LoadPipeline (stream) depth-only sem PS. Refcount espelha o real.
// Limite conhecido: identidade COM parcial. QI de IIDs que o wrapper nao
// declara devolve o objeto real; se o ultimo Release vier por esse ponteiro, o
// wrapper (poucos bytes, um por biblioteca) vaza. Aceito: o jogo usa a
// interface que recebeu.
class PipelineLibraryHook : public ID3D12PipelineLibrary1 {
    ID3D12PipelineLibrary* m_real;
    ID3D12PipelineLibrary1* m_real1; // Sem ref propria (mesmo objeto de m_real); nulo sem stream.

    PipelineLibraryHook(ID3D12PipelineLibrary* real, ID3D12PipelineLibrary1* real1)
        : m_real(real), m_real1(real1) {
    }

public:
    static PipelineLibraryHook* Create(ID3D12PipelineLibrary* real, ID3D12PipelineLibrary1* real1) {
        void* mem = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PipelineLibraryHook));
        if (!mem) {
            return nullptr;
        }
        return new (mem) PipelineLibraryHook(real, real1);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override {
        if (!pp) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12DeviceChild) ||
            riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12PipelineLibrary) ||
            (m_real1 && riid == __uuidof(ID3D12PipelineLibrary1))) {
            *pp = static_cast<ID3D12PipelineLibrary1*>(this);
            AddRef();
            return S_OK;
        }
        return m_real->QueryInterface(riid, pp);
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return m_real->AddRef();
    }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = m_real->Release();
        if (c == 0) {
            this->~PipelineLibraryHook();
            HeapFree(GetProcessHeap(), 0, this);
        }
        return c;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override {
        return m_real->GetPrivateData(guid, size, data);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override {
        return m_real->SetPrivateData(guid, size, data);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* data) override {
        return m_real->SetPrivateDataInterface(guid, data);
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override {
        return m_real->SetName(name);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** pp) override {
        return m_real->GetDevice(riid, pp);
    }
    HRESULT STDMETHODCALLTYPE StorePipeline(LPCWSTR name, ID3D12PipelineState* pipe) override {
        return m_real->StorePipeline(name, pipe);
    }
    HRESULT STDMETHODCALLTYPE LoadComputePipeline(LPCWSTR name,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp) override {
        return m_real->LoadComputePipeline(name, desc, riid, pp);
    }
    HRESULT STDMETHODCALLTYPE LoadGraphicsPipeline(LPCWSTR name,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp) override {
        HRESULT hr = m_real->LoadGraphicsPipeline(name, desc, riid, pp);
        if (hr == E_INVALIDARG && desc &&
            desc->NumRenderTargets == 0 &&
            desc->DSVFormat != DXGI_FORMAT_UNKNOWN &&
            desc->PS.pShaderBytecode && desc->PS.BytecodeLength > 0) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC patched = *desc;
            patched.PS = {};
            // E_INVALIDARG tambem e o cache miss normal (nome ausente): o retry
            // custa uma chamada a mais.
            HRESULT retryHr = m_real->LoadGraphicsPipeline(name, &patched, riid, pp);
            LogLibRetry("LoadGraphicsPipeline", hr, retryHr, desc->PS);
            if (SUCCEEDED(retryHr)) {
                return retryHr;
            }
        }
        return hr;
    }
    SIZE_T STDMETHODCALLTYPE GetSerializedSize() override {
        return m_real->GetSerializedSize();
    }
    HRESULT STDMETHODCALLTYPE Serialize(void* data, SIZE_T size) override {
        return m_real->Serialize(data, size);
    }
    HRESULT STDMETHODCALLTYPE LoadPipeline(LPCWSTR name,
        const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pp) override {
        ID3D12PipelineLibrary1* lib1 = m_real1;
        if (!lib1) {
            return E_NOINTERFACE;
        }
        HRESULT hr = lib1->LoadPipeline(name, desc, riid, pp);
        if (hr == E_INVALIDARG && desc) {
            const D3D12_SHADER_BYTECODE* ps = ScanStream(
                desc->pPipelineStateSubobjectStream, desc->SizeInBytes);
            HRESULT retryHr = hr;
            auto load = [&](const D3D12_PIPELINE_STATE_STREAM_DESC* d) {
                return lib1->LoadPipeline(name, d, riid, pp);
            };
            if (ps && CallWithoutPs(desc, load, &retryHr)) {
                LogLibRetry("LoadPipeline", hr, retryHr, *ps);
                if (SUCCEEDED(retryHr)) {
                    return retryHr;
                }
            }
        }
        return hr;
    }
};

static HRESULT STDMETHODCALLTYPE HookedCreatePipelineLibrary(
    ID3D12Device* self,
    const void* blob,
    SIZE_T blobLen,
    REFIID riid,
    void** ppPipelineLibrary
) {
    CreatePipelineLibrary_t original = LookupOriginals(self).libCreate;
    if (!original) {
        return E_FAIL;
    }

    HRESULT hr = original(self, blob, blobLen, riid, ppPipelineLibrary);
    if (SUCCEEDED(hr) && ppPipelineLibrary && *ppPipelineLibrary) {
        ID3D12PipelineLibrary* real =
            static_cast<ID3D12PipelineLibrary*>(*ppPipelineLibrary);
        ID3D12PipelineLibrary1* lib1 = nullptr;
        if (FAILED(real->QueryInterface(__uuidof(ID3D12PipelineLibrary1),
                reinterpret_cast<void**>(&lib1)))) {
            lib1 = nullptr;
        }
        if (lib1) {
            lib1->Release(); // Ponteiro mantido sem ref: vive enquanto real viver.
        }
        PipelineLibraryHook* wrapped = PipelineLibraryHook::Create(real, lib1);
        if (wrapped) {
            *ppPipelineLibrary = wrapped;
            if (TakeBudget(&g_featureLogBudget)) {
                Log("PipelineLibrary encapsulada para retry depth-only");
            }
        }
    }
    return hr;
}

static void PatchDeviceMethods(IUnknown* deviceUnknown) {
    if (!deviceUnknown) {
        return;
    }

    ID3D12Device* device = nullptr;
    HRESULT hr = deviceUnknown->QueryInterface(IID_PPV_ARGS(&device));
    if (FAILED(hr) || !device) {
        Log("Nao foi possivel obter ID3D12Device para patchar CheckFeatureSupport");
        return;
    }

    void** vtable = *reinterpret_cast<void***>(device);
    auto has = [device](REFIID iid) {
        IUnknown* q = nullptr;
        if (FAILED(device->QueryInterface(iid, reinterpret_cast<void**>(&q))) || !q) {
            return false;
        }
        q->Release();
        return true;
    };
    bool wantStream = has(__uuidof(ID3D12Device2));
    bool wantLibrary = wantStream || has(__uuidof(ID3D12Device1));
    size_t maxIdx = wantStream ? kCreatePipelineStateVtableIndex :
        wantLibrary ? kCreatePipelineLibraryVtableIndex : kCheckFeatureSupportVtableIndex;
    MEMORY_BASIC_INFORMATION mbi {};
    SIZE_T need = sizeof(void*) * (maxIdx + 1);
    if (!vtable || VirtualQuery(vtable, &mbi, sizeof(mbi)) < sizeof(mbi) ||
        mbi.State != MEM_COMMIT || mbi.Protect == PAGE_NOACCESS ||
        (reinterpret_cast<char*>(vtable) + need >
         static_cast<char*>(mbi.BaseAddress) + mbi.RegionSize)) {
        Log("Vtable ID3D12Device ilegivel, patch abortado");
        device->Release();
        return;
    }
    if (vtable[kCheckFeatureSupportVtableIndex] ==
            reinterpret_cast<void*>(&HookedCheckFeatureSupport) &&
        vtable[kCreateGraphicsPipelineStateVtableIndex] ==
            reinterpret_cast<void*>(&HookedCreateGraphicsPipelineState) &&
        (!wantStream || vtable[kCreatePipelineStateVtableIndex] ==
            reinterpret_cast<void*>(&HookedCreatePipelineStateStream)) &&
        (!wantLibrary || vtable[kCreatePipelineLibraryVtableIndex] ==
            reinterpret_cast<void*>(&HookedCreatePipelineLibrary))) {
        device->Release();
        return; // Ja hookado por outro device da mesma vtable.
    }

    VtableHook e {};
    bool known = false;
    bool tableFull = false;
    bool protFail = false;
    bool orphan = false;
    int written = 0;
    AcquireSRWLockExclusive(&g_devicePatchLock);
    size_t count = g_vhookCount.load(std::memory_order_relaxed);
    for (size_t i = 0; i < count; ++i) {
        if (g_vhooks[i].vtable == vtable) {
            e = g_vhooks[i];
            known = true;
            break;
        }
    }
    if (!known) {
        // Vtable nova que ja tem hook nosso e copia feita por terceiro: o que
        // esta nos slots nao e original do driver (o hook dele chama o nosso,
        // virar "original" seria recursao sem fim).
        bool copy =
            vtable[kCreateGraphicsPipelineStateVtableIndex] ==
                reinterpret_cast<void*>(&HookedCreateGraphicsPipelineState) ||
            vtable[kCheckFeatureSupportVtableIndex] ==
                reinterpret_cast<void*>(&HookedCheckFeatureSupport) ||
            (wantStream && vtable[kCreatePipelineStateVtableIndex] ==
                reinterpret_cast<void*>(&HookedCreatePipelineStateStream)) ||
            (wantLibrary && vtable[kCreatePipelineLibraryVtableIndex] ==
                reinterpret_cast<void*>(&HookedCreatePipelineLibrary));
        if (copy) {
            // Pode logar com g_devicePatchLock preso: a ordem e sempre
            // patch -> log, Log() nunca toma o lock de patch.
            e = LookupOriginals(device);
            orphan = !e.vtable;
            // O CAS abaixo nao pode passar do trecho validado pelo VirtualQuery.
            if (!wantStream) {
                e.psoStream = nullptr;
            }
            if (!wantLibrary) {
                e.libCreate = nullptr;
            }
        } else {
            e.check = reinterpret_cast<CheckFeatureSupport_t>(vtable[kCheckFeatureSupportVtableIndex]);
            e.pso = reinterpret_cast<CreateGraphicsPipelineState_t>(
                vtable[kCreateGraphicsPipelineStateVtableIndex]);
            if (wantStream) {
                e.psoStream = reinterpret_cast<CreatePipelineState_t>(
                    vtable[kCreatePipelineStateVtableIndex]);
            }
            if (wantLibrary) {
                e.libCreate = reinterpret_cast<CreatePipelineLibrary_t>(
                    vtable[kCreatePipelineLibraryVtableIndex]);
            }
        }
        if (!orphan) {
            if (count >= kMaxVtableHooks) {
                tableFull = true;
            } else {
                e.vtable = vtable;
                // Publica antes de escrever na vtable: quem cair no hook ja acha a entrada.
                g_vhooks[count] = e;
                g_vhookCount.store(count + 1, std::memory_order_release);
            }
        }
    }
    if (!tableFull && !orphan) {
        // Mesma rotina para o patch inicial e para reaplicar: so troca slot que
        // ainda tem o ponteiro original do driver (CAS). Slot ja nosso ou de
        // outro hooker que veio depois (e nos chama) fica como esta. Cobre o
        // "unhook" de terceiro que restaura o original por cima do nosso.
        struct Slot { size_t idx; void* orig; void* hook; };
        const Slot slots[] = {
            { kCreateGraphicsPipelineStateVtableIndex, reinterpret_cast<void*>(e.pso),
              reinterpret_cast<void*>(&HookedCreateGraphicsPipelineState) },
            { kCheckFeatureSupportVtableIndex, reinterpret_cast<void*>(e.check),
              reinterpret_cast<void*>(&HookedCheckFeatureSupport) },
            { kCreatePipelineLibraryVtableIndex, reinterpret_cast<void*>(e.libCreate),
              reinterpret_cast<void*>(&HookedCreatePipelineLibrary) },
            { kCreatePipelineStateVtableIndex, reinterpret_cast<void*>(e.psoStream),
              reinterpret_cast<void*>(&HookedCreatePipelineStateStream) },
        };
        size_t hi = kCheckFeatureSupportVtableIndex;
        bool pending = false;
        for (const Slot& sl : slots) {
            if (sl.orig) {
                hi = sl.idx > hi ? sl.idx : hi;
                pending = pending || vtable[sl.idx] == sl.orig;
            }
        }
        if (pending) {
            DWORD oldProtect = 0;
            SIZE_T range = sizeof(void*) * (hi - kCreateGraphicsPipelineStateVtableIndex + 1);
            if (VirtualProtect(&vtable[kCreateGraphicsPipelineStateVtableIndex],
                    range, WritableProtect(&vtable[kCreateGraphicsPipelineStateVtableIndex]),
                    &oldProtect)) {
                for (const Slot& sl : slots) {
                    if (sl.orig && InterlockedCompareExchangePointer(
                            &vtable[sl.idx], sl.hook, sl.orig) == sl.orig) {
                        ++written;
                    }
                }
                DWORD ignored = 0;
                VirtualProtect(&vtable[kCreateGraphicsPipelineStateVtableIndex],
                    range, oldProtect, &ignored);
            } else {
                protFail = true;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_devicePatchLock);
    device->Release();

    if (orphan) {
        return; // LookupOriginals ja logou.
    }
    if (tableFull) {
        Log("Tabela de vtables cheia, patch ignorado");
    } else if (protFail) {
        Log("VirtualProtect falhou ao patchar metodos do ID3D12Device");
    } else if (!known) {
        Log("Patch aplicado: ID3D12Device + Device1/Device2");
    } else if (written > 0) {
        char buf[96] {};
        std::snprintf(buf, sizeof(buf),
            "Patch reaplicado: %d slot(s) tinham voltado ao original do driver", written);
        Log(buf);
    }
}

extern "C" HRESULT WINAPI D3D12CreateDevice(
    IUnknown* pAdapter,
    D3D_FEATURE_LEVEL minimumFeatureLevel,
    REFIID riid,
    void** ppDevice
) {
    static LONG s_firstLog = 0;
    if (InterlockedCompareExchange(&s_firstLog, 1, 0) == 0) {
        Log("=== d3d12.dll proxy carregado ===");
    }
    Log("=== Proxy D3D12CreateDevice interceptado ===");

    if (!LoadOriginalD3D12()) {
        if (ppDevice) {
            *ppDevice = nullptr;
        }
        return E_FAIL;
    }

    // A partir daqui IAT do exe e vtables apontam para codigo desta DLL: fixa
    // o modulo para um FreeLibrary nao deixar ponteiro solto.
    static LONG s_pinned = 0;
    if (InterlockedCompareExchange(&s_pinned, 1, 0) == 0) {
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&D3D12CreateDevice), &pinned);
    }

    // O fix sustenta ate 12_1. Pedido acima (12_2: mesh shaders, sampler
    // feedback...) passa direto: fingir suporte faria o jogo usar recurso que a
    // GPU nao tem. Vale para a sonda (ppDevice nulo) e para a criacao real.
    if (minimumFeatureLevel > D3D_FEATURE_LEVEL_12_1) {
        char buf[96] {};
        std::snprintf(buf, sizeof(buf), "FL pedido 0x%X > 12_1: repasse direto",
            static_cast<unsigned>(minimumFeatureLevel));
        Log(buf);
        return g_originalD3D12CreateDevice(pAdapter, minimumFeatureLevel, riid, ppDevice);
    }

    // Adaptador do jogo com 12_1+ ignora o fix (passthrough puro, sem hooks).
    // 12_0 ou menos segue o caminho do fix. SPIDERFIX_FORCE=1 forca o fix em
    // qualquer GPU.
    if (g_force == 0 && !AdapterNeedsFix(pAdapter)) {
        Log("GPU nativa 12_1+: bypass, fix ignorado");
        return g_originalD3D12CreateDevice(pAdapter, minimumFeatureLevel, riid, ppDevice);
    }

    EnsureMsgboxPatch();

    // 12_0 e o piso do fix; depois o nivel que o jogo pediu. Sem 11_1/11_0:
    // device abaixo de 12_0 para um jogo que pediu 12_x trava depois, entao
    // GPU assim recebe o erro do driver agora.
    const D3D_FEATURE_LEVEL tryLevels[] = {
        D3D_FEATURE_LEVEL_12_0,
        minimumFeatureLevel,
    };

    const size_t nTry = (minimumFeatureLevel == D3D_FEATURE_LEVEL_12_0) ? 1 : 2;
    // Nao esconde erro real: so insiste em nivel nao suportado ou arg invalido.
    auto retryable = [](HRESULT h) {
        return h == static_cast<HRESULT>(DXGI_ERROR_UNSUPPORTED) || h == E_INVALIDARG;
    };

    // Sonda de suporte (ppDevice nulo): mesmo loop sem log nem hooks, S_FALSE
    // se algum nivel passa.
    HRESULT hr = E_FAIL;
    for (size_t i = 0; i < nTry; ++i) {
        D3D_FEATURE_LEVEL level = tryLevels[i];
        if (ppDevice) {
            *ppDevice = nullptr;
        }
        hr = g_originalD3D12CreateDevice(pAdapter, level, riid, ppDevice);

        if (ppDevice) {
            char buf[256] {};
            std::snprintf(
                buf,
                sizeof(buf),
                "Tentativa D3D12CreateDevice FL %s: HRESULT 0x%08lX",
                FeatureLevelName(level),
                static_cast<unsigned long>(hr)
            );
            Log(buf);
        }

        if (SUCCEEDED(hr)) {
            if (!ppDevice) {
                return S_FALSE;
            }
            Log("D3D12CreateDevice liberado pelo proxy");
            PatchDeviceMethods(reinterpret_cast<IUnknown*>(*ppDevice));
            return hr;
        }
        if (!retryable(hr)) {
            break;
        }
    }

    if (ppDevice) {
        *ppDevice = nullptr;
        if (retryable(hr)) {
            Log("FALHA TOTAL - nenhum feature level funcionou");
        }
    }
    return hr;
}

extern "C" DWORD WINAPI SpiderFixVersion() {
    return SPIDERFIX_VERSION;
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) {
    return TRUE;
}
