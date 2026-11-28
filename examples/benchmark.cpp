/**
 * @file benchmark.cpp
 * @brief Apollo framework performance benchmark
 *
 * Measures the performance of each module
 */
#include "benchmark_sections.h"

#include <iostream>

using namespace std;
using namespace std::chrono;

//==============================================================================
// Main program
//==============================================================================

int main(int argc, char** argv) {
    // --models: only run the three-model scene segment (the full microbenchmark
    // segment takes 10+ minutes; run a selected segment for quick validation and
    // quiet-machine reruns); --acceptance: only run the acceptance-face segment
    // (calibration reruns go through this one, skipping the scene segment -- the
    // control-baseline rerun contract of the §5 environment discipline)
    const bool models_only =
        (argc > 1 && std::string(argv[1]) == "--models");
    if (models_only) {
        benchmarkThreeModels();
        benchmarkAcceptanceFace();
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--acceptance") {
        benchmarkAcceptanceFace();
        return 0;
    }

    cout << "========================================" << endl;
    cout << "=== Apollo Framework Benchmark ===" << endl;
    cout << "========================================" << endl;
    cout << "\nCompiler: ";
#if defined(_MSC_VER)
    cout << "MSVC " << _MSC_VER << endl;
#elif defined(__GNUC__)
    cout << "GCC " << __GNUC__ << "." << __GNUC_MINOR__ << "." << __GNUC_PATCHLEVEL__ << endl;
#elif defined(__clang__)
    cout << "Clang " << __clang_major__ << "." << __clang_minor__ << "." << __clang_PATCHLEVEL__ << endl;
#else
    cout << "Unknown" << endl;
#endif

    cout << "Build: " << (sizeof(void*) == 8 ? "x64" : "x86") << endl;
    cout << "Date: " << __DATE__ << " " << __TIME__ << endl;

    benchmarkBasicOperations();
    benchmarkContainers();
    benchmarkThreading();
    benchmarkAOI();
    benchmarkMessageProcessing();
    benchmarkMemoryPool();
    benchmarkLocks();
    benchmarkThreeModels();
    benchmarkAcceptanceFace();

    cout << "\n========================================" << endl;
    cout << "=== Benchmark Complete ===" << endl;
    cout << "========================================" << endl;

    return 0;
}
