/* Device properties as the CUDA runtime reports them on the loaded driver, plus a
 * cublasLt heuristic on a realistic problem size.  Used to tell a driver-side
 * divergence apart from a workload that legitimately has no matching algorithm.
 *
 *   gcc -O1 -I/opt/cuda/include -L/opt/cuda/lib64 docs/tests/cuda-device-props.c \
 *       -lcublasLt -lcudart -o tmp/cuda-device-props && ./tmp/cuda-device-props
 */
#include <stdio.h>
#include <stdlib.h>
#include <cublasLt.h>
#include <cuda_runtime.h>
#include <cuda.h>

static int attr(int id) {
    int v = -1;
    int rc = cudaDeviceGetAttribute(&v, id, 0);
    if (rc != 0) return -rc;   /* negative prints as the runtime error code */
    return v;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    /* cudaMemGetInfo(free, total) - the free pointer comes first. */
    size_t total = 0, free_mem = 0;
    printf("cudaSetDevice: %d\n", (int)cudaSetDevice(0));
    printf("cudaMemGetInfo: %d total=%zu MiB free=%zu MiB\n",
           (int)cudaMemGetInfo(&free_mem, &total), total / 1048576, free_mem / 1048576);
    size_t dtotal = 0, dfree = 0;
    printf("cuMemGetInfo_v2 (same process): %d total=%zu MiB free=%zu MiB\n",
           (int)cuMemGetInfo(&dfree, &dtotal), dtotal / 1048576, dfree / 1048576);
    printf("cc=%d.%d SMs=%d clock=%d MHz memclock=%d MHz bus=%d bit L2=%d KiB\n",
           attr(cudaDevAttrComputeCapabilityMajor), attr(cudaDevAttrComputeCapabilityMinor),
           attr(cudaDevAttrMultiProcessorCount), attr(cudaDevAttrClockRate) / 1000,
           attr(cudaDevAttrMemoryClockRate) / 1000, attr(cudaDevAttrGlobalMemoryBusWidth),
           attr(cudaDevAttrL2CacheSize) / 1024);
    printf("threads/block=%d regs/block=%d mapHost=%d managed=%d pageable=%d pageableHostPageTables=%d\n",
           attr(cudaDevAttrMaxThreadsPerBlock), attr(cudaDevAttrMaxRegistersPerBlock),
           attr(cudaDevAttrCanMapHostMemory), attr(cudaDevAttrManagedMemory),
           attr(cudaDevAttrPageableMemoryAccess), attr(cudaDevAttrPageableMemoryAccessUsesHostPageTables));
    printf("hostRegister=%d hostPointerForRegisteredMem=%d\n",
           attr(cudaDevAttrHostRegisterSupported), attr(cudaDevAttrCanUseHostPointerForRegisteredMem));

    cublasLtHandle_t lt = NULL;
    cublasLtMatmulDesc_t desc = NULL;
    cublasLtMatrixLayout_t la = NULL, lb = NULL, lc = NULL;
    cublasLtMatmulPreference_t pref = NULL;
    cublasLtMatmulHeuristicResult_t hit[8];
    int returned = 0;
    size_t ws_size = 32u << 20;
    void *ws = malloc(ws_size);
    float alpha = 1.0f, beta = 0.0f;
    const int n = 1024;

    cublasLtCreate(&lt);
    cublasLtMatmulDescCreate(&desc, CUBLAS_COMPUTE_32F, CUDA_R_32F);
    cublasLtMatrixLayoutCreate(&la, CUDA_R_32F, n, n, n);
    cublasLtMatrixLayoutCreate(&lb, CUDA_R_32F, n, n, n);
    cublasLtMatrixLayoutCreate(&lc, CUDA_R_32F, n, n, n);
    cublasLtMatmulPreferenceCreate(&pref);
    cublasLtMatmulPreferenceSetAttribute(pref, CUBLASLT_MATMUL_PREF_MAX_WORKSPACE_BYTES, &ws_size, sizeof(ws_size));

    int rc = cublasLtMatmulAlgoGetHeuristic(lt, desc, la, lb, lc, lc, pref, 8, hit, &returned);
    printf("heuristic 1024x1024: status=%d returned=%d\n", rc, returned);
    for (int i = 0; i < returned; i++)
        printf("  hit %d: state=%d workspace=%zu waves=%.3f\n", i, hit[i].state, hit[i].workspaceSize, hit[i].wavesCount);

    size_t bytes = (size_t)n * n * sizeof(float);
    float *in = malloc(bytes);
    for (size_t i = 0; i < bytes / sizeof(float); i++) in[i] = 1.0f;
    void *A = NULL, *B = NULL, *C = NULL;
    cudaMalloc(&A, bytes);
    cudaMalloc(&B, bytes);
    cudaMalloc(&C, bytes);
    cudaMemcpy(A, in, bytes, cudaMemcpyHostToDevice);
    cudaMemcpy(B, in, bytes, cudaMemcpyHostToDevice);

    if (returned > 0) {
        rc = cublasLtMatmul(lt, desc, &alpha, A, la, B, lb, &beta, C, lc, C, lc, &hit[0].algo, ws, ws_size, 0);
        printf("cublasLtMatmul: %d\n", rc);
        cudaDeviceSynchronize();
        float out[4];
        cudaMemcpy(out, C, 4 * sizeof(float), cudaMemcpyDeviceToHost);
        printf("C[0] = %f (expect %d)\n", out[0], n);
    }

    cublasLtMatmulPreferenceDestroy(pref);
    cublasLtMatrixLayoutDestroy(la);
    cublasLtMatrixLayoutDestroy(lb);
    cublasLtMatrixLayoutDestroy(lc);
    cublasLtMatmulDescDestroy(desc);
    cublasLtDestroy(lt);
    cudaFree(A); cudaFree(B); cudaFree(C);
    free(ws); free(in);
    return 0;
}
