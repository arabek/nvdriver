/* cublasLt matmul on the loaded driver, written with the real headers so no ctypes
 * marshalling can be blamed for a crash.  Prints each step's status.
 *
 *   gcc -O1 -I/opt/cuda/include -L/opt/cuda/lib64 docs/tests/cublaslt-matmul.c \
 *       -lcublasLt -lcudart -o tmp/cublaslt-matmul && ./tmp/cublaslt-matmul
 */
#include <stdio.h>
#include <stdlib.h>
#include <cublasLt.h>
#include <cuda_runtime.h>

int main(void) {
    cublasLtHandle_t lt = NULL;
    cublasLtMatmulDesc_t desc = NULL;
    cublasLtMatrixLayout_t la = NULL, lb = NULL, lc = NULL;
    cublasLtMatmulPreference_t pref = NULL;
    cublasLtMatmulHeuristicResult_t hit[1];
    int returned = 0;
    size_t ws_size = 1u << 20;
    void *ws = NULL;   /* device workspace: cublasLt wants a device-accessible buffer */
    float *A, *B, *C;
    float alpha = 1.0f, beta = 0.0f;

    setvbuf(stdout, NULL, _IONBF, 0);
    size_t mtot = 0, mfree = 0;
    printf("cudaMemGetInfo: %d total=%zu MiB free=%zu MiB\n", (int)cudaMemGetInfo(&mtot, &mfree),
           mtot / 1048576, mfree / 1048576);
    printf("cublasLtCreate: %d\n", (int)cublasLtCreate(&lt));
    printf("MatmulDescCreate: %d\n", (int)cublasLtMatmulDescCreate(&desc, CUBLAS_COMPUTE_32F, CUDA_R_32F));
    printf("layoutA: %d\n", (int)cublasLtMatrixLayoutCreate(&la, CUDA_R_32F, 64, 64, 64));
    printf("layoutB: %d\n", (int)cublasLtMatrixLayoutCreate(&lb, CUDA_R_32F, 64, 64, 64));
    printf("layoutC: %d\n", (int)cublasLtMatrixLayoutCreate(&lc, CUDA_R_32F, 64, 64, 64));

    /* Device pointers are not host-accessible (CUDA runtime model), so the input
     * matrices are filled in host memory and copied with cudaMemcpy, not written
     * through A/B directly. */
    float in[64 * 64];
    for (int i = 0; i < 64 * 64; i++) in[i] = 1.0f;
    printf("cudaMalloc A: %d\n", (int)cudaMalloc((void **)&A, sizeof in));
    printf("cudaMalloc B: %d\n", (int)cudaMalloc((void **)&B, sizeof in));
    printf("cudaMalloc C: %d\n", (int)cudaMalloc((void **)&C, sizeof in));
    printf("memcpy H2D A: %d\n", (int)cudaMemcpy(A, in, sizeof in, cudaMemcpyHostToDevice));
    printf("memcpy H2D B: %d\n", (int)cudaMemcpy(B, in, sizeof in, cudaMemcpyHostToDevice));
    printf("cudaMalloc ws: %d\n", (int)cudaMalloc(&ws, ws_size));
    printf("preferenceCreate: %d\n", (int)cublasLtMatmulPreferenceCreate(&pref));
    cublasLtMatmulPreferenceSetAttribute(pref, CUBLASLT_MATMUL_PREF_MAX_WORKSPACE_BYTES, &ws_size, sizeof(ws_size));
    printf("algoHeuristic: %d (returned %d)\n",
           (int)cublasLtMatmulAlgoGetHeuristic(lt, desc, la, lb, lc, lc, pref, 1, hit, &returned), returned);

    printf("algoCheck hit0: %d (workspace %zu)\n",
           (int)cublasLtMatmulAlgoCheck(lt, desc, la, lb, lc, lc, &hit[0].algo, &hit[0]), hit[0].workspaceSize);
    int rc = (int)cublasLtMatmul(lt, desc, &alpha, A, la, B, lb, &beta, C, lc, C, lc, &hit[0].algo, ws, ws_size, 0);
    printf("cublasLtMatmul: %d\n", rc);
    cudaDeviceSynchronize();
    printf("after matmul, last CUDA error: %d\n", (int)cudaGetLastError());

    float out[4];
    cudaMemcpy(out, C, 4 * sizeof(float), cudaMemcpyDeviceToHost);
    printf("C[0] = %f (expect 64)\n", out[0]);

    cublasLtMatmulPreferenceDestroy(pref);
    cublasLtMatrixLayoutDestroy(la);
    cublasLtMatrixLayoutDestroy(lb);
    cublasLtMatrixLayoutDestroy(lc);
    cublasLtMatmulDescDestroy(desc);
    cublasLtDestroy(lt);
    cudaFree(A); cudaFree(B); cudaFree(C); cudaFree(ws);
    return 0;
}
