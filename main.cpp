/*
 * udptool - minimal UDP test utility for the Sailfish OS emulator.
 *
 * Built as part of the TFG "Off-network" project to verify UDP
 * connectivity between the development host and the Sailfish
 * emulator in both directions, and multicast between emulator UEs.
 *
 * Usage:
 *   udptool [listen [<port>]]
 *       Bind to [::]:<port> (default 8008), a dual-stack socket that
 *       receives IPv4 and IPv6 on every interface, and print every
 *       received datagram.
 *   udptool send <host> <port> <message>
 *       Send a single datagram to an IP address and exit.
 *   udptool join <group> <port> <if-ip>
 *       Bind to <group>:<port>, join the group on the interface that
 *       owns <if-ip>, and print every received datagram.
 *   udptool msend <group> <port> <message> <if-ip>
 *       Send one multicast datagram with TTL 255 from <if-ip>, out of
 *       the interface that owns it.
 *   udptool --help
 *       Print the usage summary.
 *
 * <if-ip> is required because the default interface for multicast is
 * the one the route to the group uses: on the emulator and its clones
 * that is eth0, the NAT, where a join hears nothing and a send goes
 * nowhere useful, while both would report success.
 *
 * Received datagrams are printed as
 *   UDP from <address>:<port> (<n> bytes) -> <text>
 * or, if the payload has bytes outside printable ASCII,
 *   UDP from <address>:<port> (<n> bytes, hex) -> 01 02 ...
 * Results go to stdout, errors and warnings to stderr. Exit code 0 on
 * success, 1 on any error.
 *
 * Rules for this source (see the handoff document, section 4): every
 * output line ends with endl, because QTextStream buffers and "\n"
 * does not flush; no lambdas, so the source survives heredoc
 * copy-paste.
 *
 * Version 1.1 (2026-12-12) added join and msend for the multicast
 * test bench. Version 1.2 (2026-12-12) applied the independent review
 * (Documentation/testbench/reviews/2026-12-12-udptool-review.md).
 */

#include <QCoreApplication>
#include <QUdpSocket>
#include <QNetworkInterface>
#include <QTextStream>
#include <cerrno>

// Default listen port, matches the "monp" natpf rule of the emulator.
static const quint16 kDefaultPort = 8008;

// TS 24.379 10.2.1.1.1: MONP multicast is sent with TTL 255.
static const int kMulticastTtl = 255;

// Results go to stdout, errors and warnings to stderr.
static QTextStream &out()
{
    static QTextStream stream(stdout);
    return stream;
}

static QTextStream &err()
{
    static QTextStream stream(stderr);
    return stream;
}

// Print usage text. Shared by the help option and every usage error.
static void printUsage(QTextStream &stream)
{
    stream << "Usage:" << endl
           << "  udptool [listen [<port>]]                       receive datagrams on every interface (default port "
           << kDefaultPort << ")" << endl
           << "  udptool send <host> <port> <message>            send one datagram to an IP address" << endl
           << "  udptool join <group> <port> <if-ip>             receive multicast sent to <group>, joined on the interface of <if-ip>" << endl
           << "  udptool msend <group> <port> <message> <if-ip>  send one multicast datagram, TTL " << kMulticastTtl
           << ", from <if-ip>" << endl
           << "  udptool --help                                  show this help" << endl
           << endl
           << "  <group> is an IPv4 multicast address (224.0.0.0 to 239.255.255.255). Ports are 1 to 65535." << endl
           << "  <if-ip> is required: by default multicast uses the route to the group, which on the" << endl
           << "  emulator and its clones is the NAT (eth0)." << endl
           << "  Quote a <message> that contains spaces." << endl;
}

static int usageError(const QString &why)
{
    err() << "udptool: " << why << endl << endl;
    printUsage(err());
    return 1;
}

// "a.b.c.d:port" for IPv4, "[v6]:port" for IPv6. A dual-stack socket
// reports IPv4 peers as IPv4-mapped IPv6 addresses (::ffff:10.0.2.2);
// those are shown as plain IPv4.
static QString endpoint(const QHostAddress &address, quint16 port)
{
    // Qt reports a dual-stack bind to "::" as QHostAddress::Any, which
    // toIPv4Address() would turn into 0.0.0.0.
    if (address.protocol() == QAbstractSocket::AnyIPProtocol)
        return "[::]:" + QString::number(port);
    bool isV4 = false;
    const quint32 v4 = address.toIPv4Address(&isV4);
    if (isV4)
        return QHostAddress(v4).toString() + ":" + QString::number(port);
    return "[" + address.toString() + "]:" + QString::number(port);
}

// Parse a UDP port, 1 to 65535.
static bool parsePort(const char *text, quint16 *port)
{
    bool ok = false;
    const uint value = QString::fromLocal8Bit(text).toUInt(&ok);
    if (!ok || value == 0 || value > 65535) {
        err() << "udptool: invalid port '" << text << "' (1 to 65535)" << endl;
        return false;
    }
    *port = quint16(value);
    return true;
}

// Parse an IPv4 multicast group address (224.0.0.0/4).
static bool parseGroup(const char *text, QHostAddress *group)
{
    if (!group->setAddress(QString::fromLocal8Bit(text))
            || group->protocol() != QAbstractSocket::IPv4Protocol
            || !group->isMulticast()) {
        err() << "udptool: '" << text
              << "' is not an IPv4 multicast address (224.0.0.0 to 239.255.255.255)" << endl;
        return false;
    }
    return true;
}

// Find the network interface that owns the given IPv4 address.
// Returns an invalid QNetworkInterface if none does.
static QNetworkInterface interfaceFor(const QHostAddress &address)
{
    const QList<QNetworkInterface> all = QNetworkInterface::allInterfaces();
    for (int i = 0; i < all.size(); ++i) {
        const QList<QNetworkAddressEntry> entries = all.at(i).addressEntries();
        for (int j = 0; j < entries.size(); ++j) {
            if (entries.at(j).ip() == address)
                return all.at(i);
        }
    }
    return QNetworkInterface();
}

// Parse <if-ip> and find the interface that owns it. Warns (without
// failing) if that interface is down or has no multicast flag.
static bool parseInterface(const char *text, QHostAddress *ifIp, QNetworkInterface *iface)
{
    if (!ifIp->setAddress(QString::fromLocal8Bit(text))
            || ifIp->protocol() != QAbstractSocket::IPv4Protocol) {
        err() << "udptool: '" << text << "' is not an IPv4 address" << endl;
        return false;
    }
    *iface = interfaceFor(*ifIp);
    if (!iface->isValid()) {
        err() << "udptool: no interface owns " << ifIp->toString() << endl;
        return false;
    }
    const QNetworkInterface::InterfaceFlags flags = iface->flags();
    if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning))
        err() << "udptool: warning: " << iface->name() << " is not up and running" << endl;
    if (!(flags & QNetworkInterface::CanMulticast))
        err() << "udptool: warning: " << iface->name() << " has no multicast flag" << endl;
    return true;
}

// Print one received datagram. Shared by listen and join.
static void printDatagram(QUdpSocket &socket)
{
    QByteArray payload;
    payload.resize(int(socket.pendingDatagramSize()));
    QHostAddress from;
    quint16 fromPort = 0;
    const qint64 size = socket.readDatagram(payload.data(), payload.size(), &from, &fromPort);
    if (size < 0) {
        err() << "read error: " << socket.errorString() << endl;
        return;
    }
    payload.resize(int(size));

    bool printable = true;
    for (int i = 0; i < payload.size(); ++i) {
        const uchar c = uchar(payload.at(i));
        if (c < 0x20 || c > 0x7e) {
            printable = false;
            break;
        }
    }
    out() << "UDP from " << endpoint(from, fromPort) << " (" << payload.size() << " bytes";
    if (printable) {
        out() << ") -> " << payload << endl;
    } else {
        // Binary payloads (MONP, RTP) would garble the line: show hex.
        // QByteArray::toHex(separator) needs Qt 5.9, the target has 5.6.
        const QByteArray hex = payload.toHex();
        QByteArray spaced;
        for (int i = 0; i < hex.size(); i += 2) {
            if (i > 0)
                spaced += ' ';
            spaced += hex.mid(i, 2);
        }
        out() << ", hex) -> " << spaced << endl;
    }
}

// Block until datagrams arrive and print them, forever. waitForReadyRead
// works without a Qt event loop, which keeps this tool free of any
// signal/slot or lambda syntax. Stop with Ctrl+C.
static int receiveForever(QUdpSocket &socket)
{
    for (;;) {
        if (!socket.waitForReadyRead(-1)) {
            err() << "wait error: " << socket.errorString() << endl;
            return 1;
        }
        while (socket.hasPendingDatagrams())
            printDatagram(socket);
    }
}

// udptool [listen [<port>]]
static int runListen(int argc, char *argv[])
{
    if (argc > 3)
        return usageError("listen takes at most a <port>");
    quint16 port = kDefaultPort;
    if (argc == 3 && !parsePort(argv[2], &port))
        return 1;

    // Bind to every interface. Under the emulator's VirtualBox NAT the
    // forwarded packets arrive on the NAT-facing interface, not on
    // loopback, so an "Any" bind is required for host->emulator tests.
    // In Qt 5, QHostAddress::Any is the dual-stack "::" (IPv4 and IPv6).
    // ShareAddress allows coexistence with a debug instance of the app.
    QUdpSocket socket;
    if (!socket.bind(QHostAddress::Any, port,
                     QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        err() << "bind to port " << port << " failed: " << socket.errorString() << endl;
        return 1;
    }
    // Report what Qt actually bound: normally the dual-stack "::".
    const QHostAddress local = socket.localAddress();
    out() << "listening on " << endpoint(local, socket.localPort())
          << (local.protocol() == QAbstractSocket::AnyIPProtocol ? " (IPv4 and IPv6)" : " (IPv4 only)")
          << endl;
    return receiveForever(socket);
}

// udptool send <host> <port> <message>
static int runSend(int argc, char *argv[])
{
    if (argc != 5)
        return usageError("send needs exactly <host> <port> <message>");
    QHostAddress host;
    if (!host.setAddress(QString::fromLocal8Bit(argv[2]))) {
        err() << "udptool: '" << argv[2] << "' is not an IP address (names are not resolved)" << endl;
        return 1;
    }
    quint16 port = 0;
    if (!parsePort(argv[3], &port))
        return 1;

    // An unbound QUdpSocket auto-binds an ephemeral source port on the
    // first writeDatagram, which is all a one-shot send needs.
    QUdpSocket socket;
    const qint64 sent = socket.writeDatagram(QByteArray(argv[4]), host, port);
    if (sent < 0) {
        err() << "send failed: " << socket.errorString() << endl;
        return 1;
    }
    // writeDatagram is synchronous: when it returns, the datagram is in
    // the kernel's send queue, and exiting does not discard it.
    out() << "sent " << sent << " bytes to " << endpoint(host, port)
          << " from local port " << socket.localPort() << endl;
    return 0;
}

// udptool join <group> <port> <if-ip>
static int runJoin(int argc, char *argv[])
{
    if (argc != 5)
        return usageError("join needs exactly <group> <port> <if-ip>");
    QHostAddress group;
    quint16 port = 0;
    QHostAddress ifIp;
    QNetworkInterface iface;
    if (!parseGroup(argv[2], &group) || !parsePort(argv[3], &port)
            || !parseInterface(argv[4], &ifIp, &iface))
        return 1;

    // Bind to the group address itself. On Linux (and BSD) the kernel
    // then delivers to this socket only datagrams whose destination is
    // this group and port: other groups and unicast to the same port are
    // filtered out. This is a kernel property, not a Qt one (Windows
    // refuses to bind to a multicast address). It does not filter by
    // interface: with Linux's default IP_MULTICAST_ALL=1, the same group
    // arriving on another interface where this host joined it is
    // delivered too. The client separates groups this way
    // (composition.md 7.2).
    QUdpSocket socket;
    if (!socket.bind(group, port, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        err() << "bind to " << endpoint(group, port) << " failed: " << socket.errorString() << endl;
        return 1;
    }
    if (!socket.joinMulticastGroup(group, iface)) {
        // Qt 5.6 returns the socket engine's result without copying its
        // error into the socket, so errorString() would only say
        // "Unknown error". errno from the failed setsockopt is still set.
        const int code = errno;
        err() << "join " << group.toString() << " on " << iface.name()
              << " failed: " << qt_error_string(code) << endl;
        return 1;
    }
    out() << "joined " << group.toString() << " on " << iface.name() << " (" << ifIp.toString()
          << "), listening on " << endpoint(group, port) << endl;
    return receiveForever(socket);
}

// udptool msend <group> <port> <message> <if-ip>
static int runMsend(int argc, char *argv[])
{
    if (argc != 6)
        return usageError("msend needs exactly <group> <port> <message> <if-ip>");
    QHostAddress group;
    quint16 port = 0;
    QHostAddress ifIp;
    QNetworkInterface iface;
    if (!parseGroup(argv[2], &group) || !parsePort(argv[3], &port)
            || !parseInterface(argv[5], &ifIp, &iface))
        return 1;

    // Bind to <if-ip> itself, for three reasons:
    // - Qt applies socket options only to a socket that exists, and
    //   bind() is what creates it.
    // - The address is IPv4, so the socket is IPv4-only and Qt sets the
    //   IPv4 options (IP_MULTICAST_TTL, IP_MULTICAST_IF). On a dual-stack
    //   socket bound to "::", Qt 5.6 sets the IPv6 options instead, which
    //   IPv4 traffic ignores: it would leave with TTL 1 by the default
    //   route.
    // - The datagram's source address is then <if-ip>, not just the
    //   first address of its interface.
    QUdpSocket socket;
    if (!socket.bind(ifIp, 0)) {
        err() << "bind to " << ifIp.toString() << " failed: " << socket.errorString() << endl;
        return 1;
    }
    socket.setSocketOption(QAbstractSocket::MulticastTtlOption, kMulticastTtl);  // 24.379 10.2.1.1.1
    socket.setMulticastInterface(iface);

    // Both setters return void and fail silently: read back what the
    // kernel actually has, and refuse to send otherwise.
    const int ttl = socket.socketOption(QAbstractSocket::MulticastTtlOption).toInt();
    if (ttl != kMulticastTtl) {
        err() << "udptool: the multicast TTL is " << ttl << ", not " << kMulticastTtl << endl;
        return 1;
    }
    const QNetworkInterface outIface = socket.multicastInterface();
    if (!outIface.isValid() || outIface.index() != iface.index()) {
        err() << "udptool: the outgoing multicast interface is "
              << (outIface.isValid() ? outIface.name() : QString("the default"))
              << ", not " << iface.name() << endl;
        return 1;
    }

    const qint64 sent = socket.writeDatagram(QByteArray(argv[4]), group, port);
    if (sent < 0) {
        err() << "msend failed: " << socket.errorString() << endl;
        return 1;
    }
    // Synchronous, as in send: nothing to wait for before exiting.
    out() << "sent " << sent << " bytes to " << endpoint(group, port)
          << " from " << endpoint(socket.localAddress(), socket.localPort())
          << " via " << outIface.name() << ", TTL " << ttl << endl;
    return 0;
}

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    // No arguments: listen on the default port.
    const QByteArray command = argc >= 2 ? QByteArray(argv[1]) : QByteArray("listen");
    if (command == "--help" || command == "-h") {
        if (argc != 2)
            return usageError("--help takes no arguments");
        printUsage(out());
        return 0;
    }
    if (command == "listen")
        return runListen(argc, argv);
    if (command == "send")
        return runSend(argc, argv);
    if (command == "join")
        return runJoin(argc, argv);
    if (command == "msend")
        return runMsend(argc, argv);
    return usageError("unknown command '" + QString::fromLocal8Bit(argv[1]) + "'");
}
