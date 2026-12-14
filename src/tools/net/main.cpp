// MultiseatNetCtl: the seat network address driver (drivers/net) by hand, and a socket probe.
//
//   MultiseatNetCtl status                          sockets moved per seat (driver counters)
//   MultiseatNetCtl seat <account> <ip> [prefix] [--dual] [--for N]
//                                                   puts <account>'s sockets on <ip> until Enter
//                                                   (or N seconds); needs admin and the driver
//                                                   installed, and Splitseat off (one owner)
//   MultiseatNetCtl probe [ip [port]]               what this process's sockets get: binds,
//                                                   connections, dual-stack IPv6 (any user)
//   MultiseatNetCtl localhost                       servers on "any address" reached through 127.0.0.1
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <multiseat/net_redirect.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace multiseat;

namespace {

std::string Name(const sockaddr_storage& ss)
{
    char host[INET6_ADDRSTRLEN] = {};
    unsigned port = 0;
    if (ss.ss_family == AF_INET) {
        auto* a = (const sockaddr_in*)&ss;
        inet_ntop(AF_INET, &a->sin_addr, host, sizeof(host));
        port = ntohs(a->sin_port);
        return std::string(host) + ":" + std::to_string(port);
    }
    auto* a = (const sockaddr_in6*)&ss;
    inet_ntop(AF_INET6, &a->sin6_addr, host, sizeof(host));
    port = ntohs(a->sin6_port);
    return "[" + std::string(host) + "]:" + std::to_string(port);
}

std::string Local(SOCKET s)
{
    sockaddr_storage ss{};
    int len = sizeof(ss);
    if (getsockname(s, (sockaddr*)&ss, &len) != 0) return "getsockname error " + std::to_string(WSAGetLastError());
    return Name(ss);
}

void Report(const char* what, SOCKET s, int rc)
{
    if (rc != 0) printf("  %-44s error %d\n", what, WSAGetLastError());
    else printf("  %-44s %s\n", what, Local(s).c_str());
}

SOCKET Bind4(int type, uint16_t port, const char* what)
{
    SOCKET s = socket(AF_INET, type, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    Report(what, s, bind(s, (sockaddr*)&a, sizeof(a)));
    return s;
}

SOCKET Bind6(int type, uint16_t port, bool v6only, const char* what)
{
    SOCKET s = socket(AF_INET6, type, 0);
    DWORD only = v6only ? 1 : 0;
    setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&only, sizeof(only));
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(port);
    Report(what, s, bind(s, (sockaddr*)&a, sizeof(a)));
    return s;
}

int Probe(const char* remoteIp, uint16_t remotePort)
{
    printf("Probe (pid %lu):\n", GetCurrentProcessId());
    SOCKET a = Bind4(SOCK_STREAM, 0, "TCP bind 0.0.0.0:0");
    listen(a, 1);
    SOCKET b = Bind4(SOCK_DGRAM, 0, "UDP bind 0.0.0.0:0");
    SOCKET c = Bind6(SOCK_STREAM, 0, false, "TCP bind [::]:0 dual-stack");
    SOCKET d = Bind6(SOCK_STREAM, 0, true, "TCP bind [::]:0 IPv6 only");
    SOCKET lo = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in la{};
    la.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &la.sin_addr);
    Report("TCP bind 127.0.0.1:0 (left alone)", lo, bind(lo, (sockaddr*)&la, sizeof(la)));

    // The same port twice, as games that open an IPv4 and an IPv6 socket do.
    SOCKET e = Bind4(SOCK_DGRAM, 47777, "UDP bind 0.0.0.0:47777");
    SOCKET f = Bind6(SOCK_DGRAM, 47777, true, "UDP bind [::]:47777 IPv6 only (same port)");

    if (remoteIp) {
        sockaddr_in r{};
        r.sin_family = AF_INET;
        r.sin_port = htons(remotePort);
        inet_pton(AF_INET, remoteIp, &r.sin_addr);
        SOCKET t = socket(AF_INET, SOCK_STREAM, 0);
        std::string what = std::string("TCP connect ") + remoteIp + ":" + std::to_string(remotePort) + " (no bind)";
        Report(what.c_str(), t, connect(t, (sockaddr*)&r, sizeof(r)));
        SOCKET u = socket(AF_INET, SOCK_DGRAM, 0);
        what = std::string("UDP sendto ") + remoteIp + " (no bind)";
        const int sent = sendto(u, "x", 1, 0, (sockaddr*)&r, sizeof(r));
        Report(what.c_str(), u, sent == 1 ? 0 : -1);
        // A client that binds port 0 itself, then sends: the address shows in the peer's view
        // only (getsockname stays 0.0.0.0 on an unconnected UDP socket), so connect() it.
        what = std::string("UDP bind 0.0.0.0:0, connect ") + remoteIp;
        Report(what.c_str(), b, connect(b, (sockaddr*)&r, sizeof(r)));
        send(b, "y", 1, 0);
        SOCKET v = socket(AF_INET6, SOCK_STREAM, 0);
        DWORD only = 0;
        setsockopt(v, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&only, sizeof(only));
        sockaddr_in6 r6{};
        r6.sin6_family = AF_INET6;
        r6.sin6_port = htons(remotePort);
        r6.sin6_addr.u.Byte[10] = 0xff;
        r6.sin6_addr.u.Byte[11] = 0xff;
        memcpy(&r6.sin6_addr.u.Byte[12], &r.sin_addr, 4);
        what = std::string("TCP dual-stack connect ::ffff:") + remoteIp;
        Report(what.c_str(), v, connect(v, (sockaddr*)&r6, sizeof(r6)));
        SOCKET w = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in lr{};
        lr.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &lr.sin_addr);
        sockaddr_storage ls{};
        int len = sizeof(ls);
        getsockname(lo, (sockaddr*)&ls, &len);
        listen(lo, 1);
        lr.sin_port = ((sockaddr_in*)&ls)->sin_port;
        Report("TCP connect 127.0.0.1 (left alone)", w, connect(w, (sockaddr*)&lr, sizeof(lr)));
    }
    for (SOCKET s : { a, b, c, d, e, f, lo }) closesocket(s);
    return 0;
}

sockaddr_in Loopback(uint16_t port)
{
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

// UDP datagram from 'from' to 127.0.0.1:port arrives at 'server'? Prints where it came from.
void UdpCheck(const char* what, SOCKET from, SOCKET server, uint16_t port)
{
    sockaddr_in to = Loopback(port);
    const int sent = sendto(from, "ping", 4, 0, (sockaddr*)&to, sizeof(to));
    if (sent != 4) { printf("  %-48s send error %d\n", what, WSAGetLastError()); return; }
    DWORD timeout = 1000;
    setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
    char buf[16];
    sockaddr_storage src{};
    int len = sizeof(src);
    if (recvfrom(server, buf, sizeof(buf), 0, (sockaddr*)&src, &len) < 0) printf("  %-48s not received (%d)\n", what, WSAGetLastError());
    else printf("  %-48s received from %s\n", what, Name(src).c_str());
}

// localhost per seat: servers on "any address" (moved onto the seat's address) reached through
// 127.0.0.1, a loopback-only server left alone, a closed server forgotten.
int Localhost()
{
    printf("localhost (pid %lu):\n", GetCurrentProcessId());
    SOCKET tcp = Bind4(SOCK_STREAM, 47791, "TCP server bind 0.0.0.0:47791");
    listen(tcp, 4);
    SOCKET udp = Bind4(SOCK_DGRAM, 47790, "UDP server bind 0.0.0.0:47790");
    SOCKET lo = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in la = Loopback(47792);
    Report("TCP server bind 127.0.0.1:47792 (loopback only)", lo, bind(lo, (sockaddr*)&la, sizeof(la)));
    listen(lo, 4);

    auto tcpConnect = [](const char* what, uint16_t port) {
        SOCKET c = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in to = Loopback(port);
        const int rc = connect(c, (sockaddr*)&to, sizeof(to));
        if (rc != 0) printf("  %-48s error %d\n", what, WSAGetLastError());
        else {
            sockaddr_storage peer{};
            int len = sizeof(peer);
            getpeername(c, (sockaddr*)&peer, &len);
            printf("  %-48s %s -> %s\n", what, Local(c).c_str(), Name(peer).c_str());
        }
        closesocket(c);
    };
    tcpConnect("TCP connect 127.0.0.1:47791 (own server)", 47791);
    tcpConnect("TCP connect 127.0.0.1:47792 (loopback server)", 47792);
    tcpConnect("TCP connect 127.0.0.1:47793 (nothing there)", 47793);

    SOCKET u1 = socket(AF_INET, SOCK_DGRAM, 0);
    UdpCheck("UDP sendto 127.0.0.1:47790 (no bind)", u1, udp, 47790);
    SOCKET u2 = Bind4(SOCK_DGRAM, 0, "UDP client bind 0.0.0.0:0");
    UdpCheck("UDP sendto 127.0.0.1:47790 (bound client)", u2, udp, 47790);
    SOCKET u3 = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in to = Loopback(47790);
    Report("UDP connect 127.0.0.1:47790", u3, connect(u3, (sockaddr*)&to, sizeof(to)));
    if (send(u3, "ping", 4, 0) == 4) {
        char buf[16];
        sockaddr_storage src{};
        int len = sizeof(src);
        if (recvfrom(udp, buf, sizeof(buf), 0, (sockaddr*)&src, &len) >= 0) printf("  %-48s received from %s\n", "  ...its datagram", Name(src).c_str());
        else printf("  %-48s not received\n", "  ...its datagram");
    } else {
        printf("  %-48s send error %d\n", "  ...its datagram", WSAGetLastError());
    }

    closesocket(tcp);
    Sleep(200);
    tcpConnect("TCP connect 127.0.0.1:47791 (server closed)", 47791);
    for (SOCKET s : { udp, lo, u1, u2, u3 }) closesocket(s);
    return 0;
}

int Status()
{
    NetRedirect net;
    MSNET_STATS st{};
    if (!net.Stats(st)) { fprintf(stderr, "%s\n", net.LastError().c_str()); return 1; }
    for (int i = 0; i < MSNET_MAX_SEATS; ++i)
        printf("seat %d: %ld binds, %ld connections moved (%ld localhost), %ld server ports, %ld errors (last 0x%08lX)\n", i,
               st.Seats[i].Binds, st.Seats[i].Connects, st.Seats[i].Localhost, st.Seats[i].Ports, st.Seats[i].Errors,
               (unsigned long)st.Seats[i].LastStatus);
    return 0;
}

int Seat(int argc, char** argv)
{
    if (argc < 4) { fprintf(stderr, "usage: seat <account> <ip> [prefix] [--dual] [--for N]\n"); return 2; }
    NetSeatRule r;
    std::string err;
    r.sid = strncmp(argv[2], "S-1-", 4) == 0 ? argv[2] : AccountSid(argv[2], &err);
    if (r.sid.empty()) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    if (!ParseIpv4(argv[3], r.ipv4)) { fprintf(stderr, "bad address %s\n", argv[3]); return 2; }
    int prefix = 24, seconds = -1;
    for (int i = 4; i < argc; ++i) {
        if (!strcmp(argv[i], "--dual")) r.dualStack = true;
        else if (!strcmp(argv[i], "--for") && i + 1 < argc) seconds = atoi(argv[++i]);
        else prefix = atoi(argv[i]);
    }
    r.mask = PrefixToMask(prefix);
    r.local = LocalIpv4Addresses();
    NetRedirect net;
    if (!net.StartDriver() || !net.Apply({ r }) || !net.ResetStats()) { fprintf(stderr, "%s\n", net.LastError().c_str()); return 1; }
    printf("%s (%s) -> %s/%d%s\n", argv[2], r.sid.c_str(), argv[3], prefix, r.dualStack ? ", dual-stack too" : "");
    if (seconds >= 0) {
        printf("for %d s\n", seconds);
        Sleep(seconds * 1000);
    } else {
        printf("Enter removes it\n");
        (void)getchar();
    }
    Status();
    net.Close();
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0); // every line out at once, even if the process is killed
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    const std::string cmd = argc > 1 ? argv[1] : "";
    if (cmd == "status") return Status();
    if (cmd == "seat") return Seat(argc, argv);
    if (cmd == "probe") return Probe(argc > 2 ? argv[2] : nullptr, (uint16_t)(argc > 3 ? atoi(argv[3]) : 80));
    if (cmd == "localhost") return Localhost();
    fprintf(stderr,
            "MultiseatNetCtl status\n"
            "MultiseatNetCtl seat <account|SID> <ip> [prefix] [--dual] [--for N]\n"
            "MultiseatNetCtl localhost\n"
            "MultiseatNetCtl probe [ip [port]]\n");
    return 2;
}
