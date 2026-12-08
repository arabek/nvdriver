// Order test for the cudaMemGetInfo zero: driver API before and after libcudart's first call.
// Build and run:
//   gcc -O1 -I/opt/cuda/include -L/opt/cuda/lib64 docs/tests/meminfo-order.c -lcudart -lcuda -o tmp/meminfo-order
//   ./tmp/meminfo-order
#include <stdio.h>
#include <cuda.h>
#include <cuda_runtime.h>
int main(void) {
    size_t f = 0, t = 0;
    printf("A driver-API only, before any cudart call: cuMemGetInfo %d free=%zu total=%zu\n",
           (int)cuMemGetInfo(&f, &t), f, t);
    printf("B cudaMemGetInfo: %d free=%zu total=%zu\n", (int)cudaMemGetInfo(&f, &t), f, t);
    size_t f2 = 0, t2 = 0;
    printf("C driver API again: %d free=%zu total=%zu\n", (int)cuMemGetInfo(&f2, &t2), f2, t2);
    int v = -1;
    printf("D cudaDeviceGetAttribute(clock): %d value=%d\n",
           (int)cudaDeviceGetAttribute(&v, cudaDevAttrClockRate, 0), v);
    size_t f3 = 0, t3 = 0;
    printf("E driver API again: %d free=%zu total=%zu\n", (int)cuMemGetInfo(&f3, &t3), f3, t3);
    return 0;
}
