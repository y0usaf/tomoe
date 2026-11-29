#include <dlfcn.h>
#include <stdio.h>

struct nvml_utilization { unsigned gpu, memory; };
struct nvml_memory { unsigned version; unsigned long long total, reserved, free, used; };

int main(void) {
    void *library = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) library = dlopen("/run/opengl-driver/lib/libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) return 2;
    int (*init)(void) = (int (*)(void))dlsym(library, "nvmlInit_v2");
    int (*shutdown)(void) = (int (*)(void))dlsym(library, "nvmlShutdown");
    int (*count)(unsigned *) = (int (*)(unsigned *))dlsym(library, "nvmlDeviceGetCount_v2");
    int (*handle)(unsigned, void **) = (int (*)(unsigned, void **))dlsym(library, "nvmlDeviceGetHandleByIndex_v2");
    int (*utilization)(void *, struct nvml_utilization *) =
        (int (*)(void *, struct nvml_utilization *))dlsym(library, "nvmlDeviceGetUtilizationRates");
    int (*memory)(void *, struct nvml_memory *) =
        (int (*)(void *, struct nvml_memory *))dlsym(library, "nvmlDeviceGetMemoryInfo_v2");
    int (*temperature)(void *, int, unsigned *) =
        (int (*)(void *, int, unsigned *))dlsym(library, "nvmlDeviceGetTemperature");
    if (!init || !count || !handle || !utilization || !memory || !temperature || init()) {
        dlclose(library);
        return 2;
    }
    unsigned devices = 0;
    if (!count(&devices)) {
        for (unsigned index = 0; index < devices; index++) {
            void *device = NULL;
            struct nvml_utilization rates = { 0, 0 };
            struct nvml_memory info = { .version = (unsigned)sizeof(info) | 2u << 24 };
            unsigned celsius = 0;
            if (handle(index, &device) || utilization(device, &rates) ||
                    memory(device, &info) || temperature(device, 0, &celsius))
                continue;
            printf("%u %u %u %u %u\n", index, rates.gpu, (unsigned)(info.used >> 20),
                (unsigned)(info.total >> 20), celsius);
        }
    }
    fflush(stdout);
    if (shutdown) shutdown();
    return 0;
}
