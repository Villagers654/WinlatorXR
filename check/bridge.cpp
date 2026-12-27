// Synthetic receiving endpoint. Test code stays outside the production DLL.
#include <windows.h>
extern "C" __declspec(dllexport) LONG WINAPI WxrBridgeCall(unsigned code, void* data) {
    static auto test = reinterpret_cast<decltype(&WxrBridgeCall)>(
        GetProcAddress(GetModuleHandleW(nullptr), "ReceiveTestFrame"));
    return test ? test(code, data) : -1;
}
