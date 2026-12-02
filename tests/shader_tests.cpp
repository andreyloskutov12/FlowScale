// Compile the shipped shaders with the actual Windows HLSL compiler.
// No GPU/device required; checks includes and compiler errors missed by math CI.
#include <windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <filesystem>
#include <cstdio>

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) return 2;
    unsigned count = 0, failed = 0;
    for (int i = 1; i < argc; ++i) {
        std::error_code ec;
        const std::filesystem::path dir(argv[i]);
        std::filesystem::directory_iterator it(dir, ec), end;
        if (ec) { std::fprintf(stderr, "Cannot enumerate shader directory\n"); return 2; }
        for (; it != end; it.increment(ec)) {
            if (ec) return 2;
            if (it->path().extension() != L".hlsl") continue;
            ++count;
            Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
            const HRESULT hr = D3DCompileFromFile(it->path().c_str(), nullptr,
                D3D_COMPILE_STANDARD_FILE_INCLUDE, "main", "cs_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                code.GetAddressOf(), errors.GetAddressOf());
            if (FAILED(hr)) {
                ++failed;
                std::fprintf(stderr, "%s: HRESULT 0x%08lX\n%s\n",
                    it->path().filename().string().c_str(),
                    static_cast<unsigned long>(hr),
                    errors ? static_cast<const char*>(errors->GetBufferPointer()) : "(no diagnostics)");
            }
        }
        if (ec) return 2;
    }
    std::printf("HLSL compiled: %u/%u\n", count - failed, count);
    return count == 0 || failed != 0 ? 1 : 0;
}
