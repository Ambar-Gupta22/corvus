#include <corvus/http_transport.h>

#ifdef _WIN32
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
void* corvusPluginEntry() {
    static const corvus::HttpTransportPtr transport = corvus::defaultHttpTransport();
    return transport.get();
}
