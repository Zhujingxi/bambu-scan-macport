/* dxgiprobe: the GPU memory numbers Bambu Scan's StatusMonitor sees (utils.dll SystemInfoProviderWin reads
   DXGI adapters; it pauses scans when "free GPU memory" drops below ~0.5 GiB). Under Wine these come
   from wined3d, which runs on whatever opengl32.dll sits next to the exe.
   usage: dxgiprobe.exe */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <dxgi1_4.h>
#include <stdio.h>

int main(void)
{
    IDXGIFactory1 *factory;
    IDXGIAdapter1 *adapter;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory);

    if (FAILED(hr)) { printf("CreateDXGIFactory1 failed 0x%lx\n", hr); return 1; }
    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(factory, i, &adapter) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        IDXGIAdapter3 *a3;
        IDXGIAdapter1_GetDesc1(adapter, &d);
        printf("adapter %u: %ls vendor %04x device %04x\n  dedicated video %llu MiB, dedicated system %llu MiB, shared system %llu MiB\n",
               i, d.Description, d.VendorId, d.DeviceId, (unsigned long long)d.DedicatedVideoMemory >> 20,
               (unsigned long long)d.DedicatedSystemMemory >> 20, (unsigned long long)d.SharedSystemMemory >> 20);
        if (SUCCEEDED(IDXGIAdapter1_QueryInterface(adapter, &IID_IDXGIAdapter3, (void **)&a3))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO local, nonlocal;
            IDXGIAdapter3_QueryVideoMemoryInfo(a3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
            IDXGIAdapter3_QueryVideoMemoryInfo(a3, 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal);
            printf("  local budget %llu MiB usage %llu MiB | non-local budget %llu MiB usage %llu MiB\n",
                   (unsigned long long)local.Budget >> 20, (unsigned long long)local.CurrentUsage >> 20,
                   (unsigned long long)nonlocal.Budget >> 20, (unsigned long long)nonlocal.CurrentUsage >> 20);
            IDXGIAdapter3_Release(a3);
        }
        IDXGIAdapter1_Release(adapter);
    }
    IDXGIFactory1_Release(factory);
    return 0;
}
