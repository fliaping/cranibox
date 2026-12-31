#pragma once
#include <winsock2.h>
#include <memory>
#include <string>

namespace tv::http {
class DirectTls {
    struct Identity;
    std::unique_ptr<Identity> identity;
    friend struct ServerStream;
public:
    DirectTls();
    ~DirectTls();
    std::string load(const std::wstring& path);
};

struct ServerStream {
    SOCKET fd;
    explicit ServerStream(SOCKET s) : fd(s) {}
    ~ServerStream();
    bool handshake(DirectTls& tls);
    bool secure() const { return ssl != nullptr; }
    int read(char* p, int size);
    int write(const char* p, int size);
    void closeNotify();
private:
    struct Context;
    Context* ssl = nullptr;
};
}
