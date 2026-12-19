// An existing gfx906_60 FindDB shape. Run from a new working directory with the
// installed rocm/bin in PATH, a fresh per-user cache, and no system-DB override.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <hip/hip_runtime_api.h>
#include <miopen/miopen.h>
#include <array>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#define CHECK(call) do { auto status = (call); if (status != 0) throw std::runtime_error( \
    std::string(#call) + " returned " + std::to_string(static_cast<int>(status))); } while (false)

static void show_module(const wchar_t* name) {
    wchar_t path[32768];
    HMODULE module = GetModuleHandleW(name);
    if (!module || !GetModuleFileNameW(module, path, 32768)) throw std::runtime_error("DLL path unavailable");
    std::wcout << name << L"=" << path << std::endl;
}

int main(int argc, char** argv) try {
    if (argc != 2 && !(argc == 3 && std::string(argv[2]) == "--find")) return 64;
    int device = std::stoi(argv[1]);
    CHECK(hipSetDevice(device));
    hipDeviceProp_t prop{};
    CHECK(hipGetDeviceProperties(&prop, device));
    char pci[32]{};
    CHECK(hipDeviceGetPCIBusId(pci, sizeof(pci), device));
    std::cout << "gpu=" << device << " arch=" << prop.gcnArchName
              << " cu=" << prop.multiProcessorCount << " pci=" << pci << std::endl;
    if (std::string(prop.gcnArchName).substr(0,6) != "gfx906" || prop.multiProcessorCount != 60)
        throw std::runtime_error("fixture requires gfx906 with 60 compute units");
    show_module(L"amdhip64_7.dll");

    constexpr int N = 2, C = 24, K = 6;
    std::array<float, N*C> x{};
    std::array<float, K*C> w{};
    std::array<float, N*K> actual{}, expected{};
    for (size_t i=0; i<x.size(); ++i) x[i] = float(int(i%7)-3);
    for (size_t i=0; i<w.size(); ++i) w[i] = float(int(i%5)-2);
    for (int n=0; n<N; ++n) for (int k=0; k<K; ++k)
        for (int c=0; c<C; ++c) expected[n*K+k] += x[n*C+c]*w[k*C+c];

    miopenHandle_t h{};
    miopenTensorDescriptor_t xd{}, wd{}, yd{};
    miopenConvolutionDescriptor_t conv{};
    CHECK(miopenCreate(&h));
    show_module(L"MIOpen.dll");
    show_module(L"hiprtc0717.dll");
    show_module(L"amd_comgr0717.dll");
    CHECK(miopenCreateTensorDescriptor(&xd));
    CHECK(miopenCreateTensorDescriptor(&wd));
    CHECK(miopenCreateTensorDescriptor(&yd));
    CHECK(miopenSet4dTensorDescriptor(xd, miopenFloat, N, C, 1, 1));
    CHECK(miopenSet4dTensorDescriptor(wd, miopenFloat, K, C, 1, 1));
    CHECK(miopenSet4dTensorDescriptor(yd, miopenFloat, N, K, 1, 1));
    CHECK(miopenCreateConvolutionDescriptor(&conv));
    CHECK(miopenInitConvolutionDescriptor(conv, miopenConvolution, 0, 0, 1, 1, 1, 1));
    void *dx=nullptr, *dw=nullptr, *dy=nullptr, *scratch=nullptr;
    CHECK(hipMalloc(&dx, sizeof(x)));
    CHECK(hipMalloc(&dw, sizeof(w)));
    CHECK(hipMalloc(&dy, sizeof(actual)));
    CHECK(hipMemcpy(dx, x.data(), sizeof(x), hipMemcpyHostToDevice));
    CHECK(hipMemcpy(dw, w.data(), sizeof(w), hipMemcpyHostToDevice));
    if (argc == 3) {
        CHECK(miopenSetConvolutionFindMode(conv, miopenConvolutionFindModeNormal));
        size_t bytes=0;
        CHECK(miopenConvolutionForwardGetWorkSpaceSize(h, wd, xd, conv, yd, &bytes));
        if (bytes) CHECK(hipMalloc(&scratch, bytes));
        std::array<miopenConvAlgoPerf_t, 8> found{};
        int returned=0;
        CHECK(miopenFindConvolutionForwardAlgorithm(h, xd, dx, wd, dw, conv, yd, dy,
                  static_cast<int>(found.size()), &returned, found.data(), scratch, bytes, false));
        if (returned < 1) throw std::runtime_error("Find returned no convolution algorithm");
        std::cout << "Find returned " << returned << " algorithms" << std::endl;
        if (scratch) { CHECK(hipFree(scratch)); scratch=nullptr; }
    }
    size_t count = 0;
    CHECK(miopenConvolutionForwardGetSolutionCount(h, wd, xd, conv, yd, &count));
    if (!count || count > 256) throw std::runtime_error("unexpected solution count");
    std::vector<miopenConvSolution_t> solutions(count);
    CHECK(miopenConvolutionForwardGetSolution(h, wd, xd, conv, yd, solutions.size(), &count, solutions.data()));
    if (!count) throw std::runtime_error("no solution returned");
    const auto& selected = solutions.front();
    std::cout << "solutions=" << count << " selected=" << selected.solution_id
              << " time_ms=" << selected.time << " workspace=" << selected.workspace_size << std::endl;

    const size_t checks = argc == 3 ? count : 1;
    for (size_t index=0; index<checks; ++index) {
        const auto& solution = solutions[index];
        std::cout << "checking solution=" << solution.solution_id << std::endl;
        if (solution.workspace_size) CHECK(hipMalloc(&scratch, solution.workspace_size));
        CHECK(hipMemset(dy, 0xff, sizeof(actual)));
        CHECK(miopenConvolutionForwardImmediate(h, wd, dw, xd, dx, conv, yd, dy,
                  scratch, solution.workspace_size, solution.solution_id));
        CHECK(hipDeviceSynchronize());
        CHECK(hipMemcpy(actual.data(), dy, sizeof(actual), hipMemcpyDeviceToHost));
        if (actual != expected)
            throw std::runtime_error("incorrect convolution output for solution " +
                                     std::to_string(solution.solution_id));
        if (scratch) { CHECK(hipFree(scratch)); scratch=nullptr; }
    }
    CHECK(miopenDestroyConvolutionDescriptor(conv));
    CHECK(miopenDestroyTensorDescriptor(yd));
    CHECK(miopenDestroyTensorDescriptor(wd));
    CHECK(miopenDestroyTensorDescriptor(xd));
    CHECK(miopenDestroy(h));
    CHECK(hipFree(dy));
    CHECK(hipFree(dw));
    CHECK(hipFree(dx));
    std::cout << "PASS " << checks*actual.size() << " exact FP32 outputs" << std::endl;
    return 0;
} catch (const std::exception& err) {
    std::cerr << "FAIL " << err.what() << std::endl;
    return 1;
}
