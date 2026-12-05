
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QSignalSpy>
#include <QSslCertificateExtension>
#include <QSslSocket>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtTest>

#include "ink.h"
#include "inkrenderer.h"
#include "padserver.h"
#include "padtls.h"
#include "theme.h"
#include "tidy.h"
#include "translator.h"
#include "websocket.h"

namespace {

StrokePtr stroke(const QString &id, const QString &tool, QVector<InkPoint> pts) {
    auto s = StrokePtr::create();
    s->id = id;
    s->tool = tool;
    s->pts = pts;
    return s;
}

void draw(InkModel &model, const QString &id, const QString &tool, QVector<InkPoint> pts) {
    QVERIFY(model.begin(stroke(id, tool, {pts.first()})));
    model.extend(id, pts.mid(1));
    model.end(id, 1000);
}

// A client frame: always masked, as browsers send them.
QByteArray clientFrame(quint8 opcode, const QByteArray &payload) {
    QByteArray frame;
    frame.append(char(0x80 | opcode));
    const char mask[4] = {0x12, 0x34, 0x56, 0x78};
    if (payload.size() < 126) {
        frame.append(char(0x80 | payload.size()));
    } else {
        frame.append(char(0x80 | 126));
        frame.append(char(payload.size() >> 8));
        frame.append(char(payload.size() & 0xFF));
    }
    frame.append(mask, 4);
    for (int i = 0; i < payload.size(); ++i)
        frame.append(char(payload[i] ^ mask[i % 4]));
    return frame;
}

int coverage(const QPainterPath &path, const QSize &size) {
    QImage image(size, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Qt::black);
    painter.drawPath(path);
    painter.end();
    int count = 0;
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x)
            count += qAlpha(image.pixel(x, y)) > 128;
    return count;
}


// Synthetic handwriting on a 1920x1080 screen. Each letter is one stroke: a
// loop sitting on the baseline, with a stem for tall letters. A word's
// strokes get ids "w<word>-<n>".
constexpr double screenW = 1920, screenH = 1080, screenAspect = screenW / screenH;

struct Pen {
    double tilt = 0;   // radians, the whole line, around the origin
    QPointF origin;
    StrokePtr make(const QString &id, QVector<QPointF> pixels) const {
        auto stroke = StrokePtr::create();
        stroke->id = id;
        stroke->tool = "pen";
        const double c = std::cos(tilt), s = std::sin(tilt);
        for (const auto &p : pixels) {
            const double dx = p.x() - origin.x(), dy = p.y() - origin.y();
            stroke->pts.append({(origin.x() + dx * c - dy * s) / screenW, (origin.y() + dx * s + dy * c) / screenH, 0.5});
        }
        return stroke;
    }
};

// Letters of one word, starting at x on the given baseline. `slant` shifts
// x by that much per pixel above the baseline.
QList<StrokePtr> word(const Pen &pen, int index, double x, double base, double size, double slant,
                      int letters = 4, bool dotted = false) {
    QList<StrokePtr> strokes;
    for (int n = 0; n < letters; ++n) {
        const double cx = x + n * 0.8 * size;
        QVector<QPointF> pts;
        for (int k = 0; k <= 24; ++k) {
            const double a = 2 * M_PI * k / 24;
            const double px = cx + 0.3 * size * std::cos(a), py = base - size / 2 + size / 2 * std::sin(a);
            pts.append({px + slant * (base - py), py});
        }
        if (n == 1)  // a tall letter, like an l
            for (int k = 0; k <= 12; ++k) {
                const double py = base - 2 * size * k / 12;
                pts.append({cx + 0.3 * size + slant * (base - py), py});
            }
        strokes.append(pen.make(QString("w%1-%2").arg(index).arg(n), pts));
    }
    if (dotted) {
        const double cx = x + 2 * 0.8 * size, py = base - 1.6 * size;
        strokes.append(pen.make(QString("w%1-dot").arg(index), {{cx + slant * (base - py), py}, {cx + 1 + slant * (base - py), py + 1}}));
    }
    return strokes;
}

// A word's baseline and body height, measured like Tidy does, in pixels.
struct Measured {
    double base, size, left, right;
};

Measured measure(const QList<StrokePtr> &strokes, const QString &prefix) {
    QVector<double> ys;
    double left = 1e9, right = -1e9;
    for (const auto &stroke : strokes)
        if (stroke->id.startsWith(prefix) && !stroke->id.endsWith("dot"))
            for (const auto &p : stroke->pts) {
                ys.append(p.y * screenH);
                left = std::min(left, p.x * screenW);
                right = std::max(right, p.x * screenW);
            }
    std::sort(ys.begin(), ys.end());
    auto at = [&](double q) { return ys[int(q * (ys.size() - 1))]; };
    return {at(0.8), at(0.8) - at(0.2), left, right};
}

double spread(const QVector<double> &values) {
    return *std::max_element(values.begin(), values.end()) - *std::min_element(values.begin(), values.end());
}

}

class OmaInkTests : public QObject {
    Q_OBJECT

    QTemporaryDir m_tlsDir;
    PadServer::Tls m_tls;

    void trustTestCertificate(QSslSocket &socket)
    {
        auto config = socket.sslConfiguration();
        config.setCaCertificates(m_tls.configuration.localCertificateChain());
        socket.setSslConfiguration(config);
    }

    static QByteArray plainRequest(quint16 port, const QByteArray &head)
    {
        QTcpSocket socket;
        socket.connectToHost(QHostAddress::LocalHost, port);
        if (!socket.waitForConnected(2000))
            return {};
        socket.write(head);
        QByteArray reply;
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < 2000 && socket.state() != QAbstractSocket::UnconnectedState &&
               !reply.contains("\"t\":\"state\"")) {
            QTest::qWait(10);
            reply += socket.readAll();
        }
        return reply + socket.readAll();
    }

    static bool runOpenssl(const QString &directory, const QStringList &arguments, QByteArray *output = nullptr)
    {
        QProcess openssl;
        openssl.setWorkingDirectory(directory);
        openssl.setProcessChannelMode(QProcess::MergedChannels);
        openssl.start("openssl", arguments);
        const bool ok = openssl.waitForFinished(20000) && openssl.exitStatus() == QProcess::NormalExit &&
                        openssl.exitCode() == 0;
        if (output)
            *output = openssl.readAll();
        return ok;
    }

    void connectTls(QSslSocket &socket, const PadServer &server)
    {
        trustTestCertificate(socket);
        socket.setPeerVerifyMode(QSslSocket::VerifyPeer);
        socket.connectToHostEncrypted(m_tls.hosts.first(), server.port());
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_tlsDir.isValid());
        QFile host(m_tlsDir.filePath("host"));
        QVERIFY(host.open(QIODevice::WriteOnly));
        QCOMPARE(host.write("127.0.0.1\n"), 10);
        host.close();
        QProcess openssl;
        openssl.setWorkingDirectory(m_tlsDir.path());
        openssl.start("openssl", {"req", "-x509", "-newkey", "rsa:2048", "-nodes",
                                   "-keyout", "key.pem", "-out", "cert.pem", "-days", "1",
                                   "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1"});
        QVERIFY(openssl.waitForFinished(10000));
        QVERIFY2(openssl.exitStatus() == QProcess::NormalExit && openssl.exitCode() == 0,
                 openssl.readAllStandardError().constData());
        QString error;
        QVERIFY2(PadServer::loadTls(m_tlsDir.path(), m_tls, error), qPrintable(error));
    }

    void acceptKeyMatchesTheRfc()
    {
        QCOMPARE(WebSocket::acceptKey("dGhlIHNhbXBsZSBub25jZQ=="), QByteArray("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
    }

    void framesRoundTrip()
    {
        const QByteArray big(70000, 'x');
        for (const QByteArray &payload : {QByteArray("hi"), QByteArray(300, 'y')}) {
            QByteArray buffer = clientFrame(WebSocket::Text, payload);
            WebSocket::Frame frame;
            QCOMPARE(WebSocket::take(buffer, frame, 1 << 20), WebSocket::Parse::Ok);
            QCOMPARE(frame.payload, payload);
            QVERIFY(buffer.isEmpty());
        }
        const QByteArray encoded = WebSocket::encode(WebSocket::Binary, big);
        QCOMPARE(encoded.size(), big.size() + 10);
    }

    void framesWaitAndRefuse()
    {
        QByteArray partial = clientFrame(WebSocket::Text, "hello").left(4);
        WebSocket::Frame frame;
        QCOMPARE(WebSocket::take(partial, frame, 1024), WebSocket::Parse::Incomplete);

        QByteArray unmasked = WebSocket::encode(WebSocket::Text, "hello");
        QCOMPARE(WebSocket::take(unmasked, frame, 1024), WebSocket::Parse::Error);

        QByteArray huge = clientFrame(WebSocket::Text, QByteArray(300, 'z'));
        QCOMPARE(WebSocket::take(huge, frame, 100), WebSocket::Parse::Error);
    }

    void strokeJsonRoundTrips()
    {
        auto s = stroke("a1", "calligraphy", {{0.1, 0.2, 0.3}, {0.4, 0.5, 0.6}});
        s->color = QColor("#0a84ff");
        s->angle = 45;
        QString error;
        const auto back = Stroke::fromJson(s->toJson(), &error);
        QVERIFY2(back, qPrintable(error));
        QCOMPARE(back->tool, QString("calligraphy"));
        QCOMPARE(back->color.name(), QString("#0a84ff"));
        QCOMPARE(back->pts.size(), 2);
        QCOMPARE(back->pts[1].p, 0.6);
        QCOMPARE(back->angle, 45.0);
    }

    void strokeJsonRejectsNonsense()
    {
        QVERIFY(!Stroke::fromJson({{"id", "x"}, {"tool", "flamethrower"}}));
        QVERIFY(!Stroke::fromJson({{"tool", "pen"}}));
        QVERIFY(!Stroke::fromJson({{"id", "x"}, {"color", "not a color"}}));
        const auto clamped = Stroke::fromJson({{"id", "x"}, {"size", 9999}});
        QCOMPARE(clamped->size, 40.0);
    }

    void undoRedoAndClear()
    {
        InkModel model;
        draw(model, "a", "pen", {{0.1, 0.1, 1}, {0.2, 0.2, 1}});
        draw(model, "b", "pen", {{0.5, 0.5, 1}, {0.6, 0.6, 1}});
        QCOMPARE(model.strokes().size(), 2);
        model.undo();
        QCOMPARE(model.strokes().size(), 1);
        model.redo();
        QCOMPARE(model.strokes().size(), 2);
        model.clear();
        QVERIFY(model.isEmpty());
        model.undo();
        QCOMPARE(model.strokes().size(), 2);
        // A new stroke after an undo drops what could be redone.
        model.undo();
        draw(model, "c", "pen", {{0.3, 0.3, 1}});
        QVERIFY(!model.canRedo());
    }

    void eraserRemovesWhatItTouchesAndUndoes()
    {
        InkModel model;
        model.setAspect(1);
        draw(model, "keep", "pen", {{0.1, 0.1, 1}, {0.2, 0.1, 1}});
        draw(model, "gone", "pen", {{0.5, 0.2, 1}, {0.5, 0.8, 1}});
        QSignalSpy removed(&model, &InkModel::removed);
        // A fast swipe across the vertical stroke, with no sample on it.
        auto eraser = stroke("e", "eraser", {{0.3, 0.5, 1}});
        eraser->size = 10;
        QVERIFY(model.begin(eraser));
        model.extend("e", {{0.7, 0.5, 1}});
        model.end("e", 1000);
        QCOMPARE(model.strokes().size(), 1);
        QCOMPARE(model.strokes().first()->id, QString("keep"));
        QCOMPARE(removed.size(), 1);
        model.undo();
        QCOMPARE(model.strokes().size(), 2);
    }

    void shapesKeepTwoCorners()
    {
        InkModel model;
        draw(model, "r", "rect", {{0.1, 0.1, 1}, {0.2, 0.3, 1}, {0.5, 0.6, 1}});
        QCOMPARE(model.strokes().first()->pts.size(), 2);
        QCOMPARE(model.strokes().first()->pts.last().x, 0.5);
    }

    void lasersFadeAndNeverCommit()
    {
        InkModel model;
        draw(model, "l", "laser", {{0.1, 0.1, 1}, {0.4, 0.4, 1}});
        QVERIFY(model.isEmpty());
        QVERIFY(model.hasFading());
        QCOMPARE(model.liveStrokes().size(), 1);
        model.prune(1000 + InkModel::laserFadeMs + 1);
        QVERIFY(!model.hasFading());
        QVERIFY(!model.canUndo());
    }

    void cancelLeavesNothingAndKeepsRedo()
    {
        InkModel model;
        draw(model, "a", "pen", {{0.1, 0.1, 1}});
        model.undo();
        QVERIFY(model.begin(stroke("palm", "pen", {{0.5, 0.5, 1}})));
        model.cancel("palm");
        QVERIFY(model.isEmpty());
        QVERIFY(model.liveStrokes().isEmpty());
        QVERIFY(model.canRedo());
    }

    void disconnectEndsAPadsStrokes()
    {
        InkModel model;
        QVERIFY(model.begin(stroke("c1:5", "pen", {{0.1, 0.1, 1}})));
        QVERIFY(model.begin(stroke("c2:5", "pen", {{0.2, 0.2, 1}})));
        model.cancelPrefix("c1:");
        QCOMPARE(model.strokes().size(), 1);
        QCOMPARE(model.liveStrokes().size(), 1);
    }

    void boardsCycle()
    {
        InkModel model;
        model.cycleBoard();
        QCOMPARE(model.board(), QString("white"));
        model.cycleBoard();
        QCOMPARE(model.board(), QString("dark"));
        model.cycleBoard();
        QCOMPARE(model.board(), QString());
        model.setBoard("plaid");
        QCOMPARE(model.board(), QString());
    }

    void penOutlineHasNoHoles()
    {
        // Back and forth over itself: pieces wound against each other would
        // cancel out where they overlap and leave gaps in the line.
        auto s = stroke("z", "pen", {{0.1, 0.5, 1}, {0.9, 0.5, 1}, {0.1, 0.52, 1}, {0.9, 0.54, 1}});
        s->size = 30;
        const QSizeF canvas(400, 400);
        const auto path = InkRenderer::filledOutline(*s, canvas);
        QVERIFY(path.contains(QPointF(200, 200)));
        QVERIFY(path.contains(QPointF(200, 204)));
        QVERIFY(path.contains(QPointF(200, 208)));
    }

    void calligraphyIsThinAlongTheNib()
    {
        // With a flat nib, a horizontal stroke is a hairline and a vertical
        // one is full width.
        const QSizeF canvas(1080, 1080);
        auto across = stroke("a", "calligraphy", {{0.2, 0.5, 1}, {0.8, 0.5, 1}});
        auto down = stroke("d", "calligraphy", {{0.5, 0.2, 1}, {0.5, 0.8, 1}});
        across->angle = down->angle = 0;
        across->size = down->size = 6;
        const int thin = coverage(InkRenderer::filledOutline(*across, canvas), canvas.toSize());
        const int thick = coverage(InkRenderer::filledOutline(*down, canvas), canvas.toSize());
        QVERIFY2(thick > thin * 6, qPrintable(QString("thin %1, thick %2").arg(thin).arg(thick)));
    }

    void inkScalesWithTheScreen()
    {
        const auto s = stroke("s", "pen", {{0.5, 0.2, 1}, {0.5, 0.8, 1}});
        const int small = coverage(InkRenderer::filledOutline(*s, {540, 540}), {540, 540});
        const int large = coverage(InkRenderer::filledOutline(*s, {1080, 1080}), {1080, 1080});
        QVERIFY(large > small * 3 && large < small * 5);
    }

    void tokenPersistsAndResets()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("state/omaink/pad-key");
        const QString first = PadServer::loadToken(path);
        QCOMPARE(first.size(), 16);
        QCOMPARE(PadServer::loadToken(path), first);
        QVERIFY(QFileInfo(path).permissions() & QFile::ReadOwner);
        QVERIFY(!(QFileInfo(path).permissions() & QFile::ReadOther));
        QVERIFY(PadServer::loadToken(path, true) != first);
    }

    void firewallFixNamesTheBlockedPort()
    {
        QTemporaryDir dir;
        const QString conf = dir.filePath("ufw.conf"), rules = dir.filePath("user.rules");
        write(conf, "ENABLED=yes\n");
        write(rules, "### tuple ### allow tcp 53317 0.0.0.0/0 any 0.0.0.0/0 in\n"
                     "### tuple ### limit tcp 22 0.0.0.0/0 any 0.0.0.0/0 in\n");
        QCOMPARE(PadServer::firewallFix(7777, conf, rules, "192.168.1.0/24"),
                 QString("sudo ufw allow from 192.168.1.0/24 to any port 7777 proto tcp comment omaink"));

        write(rules, "### tuple ### allow tcp 7000:8000 192.168.1.0/24 any 0.0.0.0/0 in\n");
        QVERIFY(PadServer::firewallFix(7777, conf, rules, "192.168.1.0/24").isEmpty());
        write(rules, "### tuple ### allow any 7777 0.0.0.0/0 any 0.0.0.0/0 in\n");
        QVERIFY(PadServer::firewallFix(7777, conf, rules, "").isEmpty());

        write(conf, "ENABLED=no\n");
        write(rules, "");
        QVERIFY(PadServer::firewallFix(7777, conf, rules, "").isEmpty());
    }

    void tlsIsOptionalButNeverHalfSetUp()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(!PadServer::tlsConfigured(dir.path()));
        QVERIFY(!PadServer::tlsConfigured(dir.filePath("missing")));
        // A host alone means the owner meant to use TLS, so it must not pass
        // as plain HTTP, and it can't load as TLS either.
        write(dir.filePath("host"), "pad.example\n");
        QVERIFY(PadServer::tlsConfigured(dir.path()));
        PadServer::Tls tls;
        QString error;
        QVERIFY(!PadServer::loadTls(dir.path(), tls, error));
        QVERIFY(error.contains("plain HTTP"));
        QVERIFY(PadServer::tlsConfigured(m_tlsDir.path()));
    }

    void plainPadWorksWithoutACertificate()
    {
        InkModel model;
        PadServer server(&model);
        server.setToken("testkey123456789");
        server.setCaptureCommand({});
        QVERIFY2(server.listen(0), qPrintable(server.errorString()));
        QVERIFY(!server.isSecure());
        for (const auto &address : server.pairingUrls()) {
            const QUrl url(address);
            QCOMPARE(url.scheme(), QString("http"));
            QCOMPARE(url.port(), int(server.port()));
            QCOMPARE(url.fragment(), QString("k=testkey123456789"));
        }

        auto request = [&](const QByteArray &head) {
            QTcpSocket socket;
            socket.connectToHost(QHostAddress::LocalHost, server.port());
            if (!socket.waitForConnected(2000))
                return QByteArray();
            socket.write(head);
            QByteArray reply;
            QElapsedTimer clock;
            clock.start();
            while (clock.elapsed() < 2000 && socket.state() != QAbstractSocket::UnconnectedState &&
                   !reply.contains("\"t\":\"state\"")) {
                QTest::qWait(10);
                reply += socket.readAll();
            }
            return reply + socket.readAll();
        };
        const QByteArray page = request("GET /pad HTTP/1.1\r\nHost: pad\r\n\r\n");
        QVERIFY(page.startsWith("HTTP/1.1 200"));
        QVERIFY(page.contains("pad.js"));
        const QByteArray upgrade = "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
        QVERIFY(request("GET /ws?k=wrongkey12345678 HTTP/1.1\r\n" + upgrade).startsWith("HTTP/1.1 403"));
        const QByteArray accepted = request("GET /ws?k=testkey123456789 HTTP/1.1\r\n" + upgrade);
        QVERIFY(accepted.startsWith("HTTP/1.1 101"));
        QVERIFY(accepted.contains("\"t\":\"state\""));
    }

    void hostFileListsSeveralNames()
    {
        QTemporaryDir dir;
        for (const char *name : {"cert.pem", "key.pem"})
            QVERIFY(QFile::copy(m_tlsDir.filePath(name), dir.filePath(name)));
        write(dir.filePath("host"), "127.0.0.1\n\nlocalhost\n");
        PadServer::Tls tls;
        QString error;
        QVERIFY2(PadServer::loadTls(dir.path(), tls, error), qPrintable(error));
        QCOMPARE(tls.hosts, QStringList({"127.0.0.1", "localhost"}));
        write(dir.filePath("host"), "127.0.0.1\nnot a host\n");
        QVERIFY(!PadServer::loadTls(dir.path(), tls, error));
    }

    void secureServerOffersTrustOverPlainHttp()
    {
        InkModel model;
        PadServer server(&model);
        server.setToken("testkey123456789");
        server.setCaptureCommand({});
        PadServer::Tls tls = m_tls;
        tls.authority = m_tls.configuration.localCertificate().toDer();
        QVERIFY2(server.listen(0, tls), qPrintable(server.errorString()));
        const quint16 port = server.port();

        const QByteArray redirect = plainRequest(port, "GET /?x=1 HTTP/1.1\r\nHost: evil.example:9\r\n\r\n");
        QVERIFY(redirect.startsWith("HTTP/1.1 302"));
        // Only to a name on the certificate, never one the request made up.
        QVERIFY(redirect.contains(QString("Location: https://127.0.0.1:%1/pad?x=1\r\n").arg(port).toUtf8()));
        QVERIFY(plainRequest(port, "GET /ws?k=testkey123456789 HTTP/1.1\r\nUpgrade: websocket\r\n"
                                   "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n").startsWith("HTTP/1.1 403"));

        const QByteArray page = plainRequest(port, "GET /trust HTTP/1.1\r\n\r\n");
        QVERIFY(page.startsWith("HTTP/1.1 200"));
        QVERIFY(page.contains(PadServer::fingerprint(tls.authority).toUtf8()));
        QVERIFY(!page.contains("testkey123456789"));
        const QByteArray profile = plainRequest(port, "GET /trust/omaink.mobileconfig HTTP/1.1\r\n\r\n");
        QVERIFY(profile.contains("Content-Type: application/x-apple-aspen-config"));
        QVERIFY(profile.contains("com.apple.security.root"));
        QVERIFY(profile.contains(tls.authority.toBase64().left(64)));
        QVERIFY(plainRequest(port, "GET /trust/omaink-ca.cer HTTP/1.1\r\n\r\n").endsWith(tls.authority));

        // The same authority always makes the same profile, so reinstalling
        // replaces it.
        QCOMPARE(PadServer::trustProfile(tls.authority, "x"), PadServer::trustProfile(tls.authority, "x"));
        QCOMPARE(PadServer::fingerprint("abc").left(8), QString("BA 78 16"));

        // A certificate from elsewhere has nothing to trust here.
        server.setTls(m_tls);
        QVERIFY(plainRequest(port, "GET /trust HTTP/1.1\r\n\r\n").startsWith("HTTP/1.1 302"));
    }

    void padSwitchesModesWhileRunning()
    {
        InkModel model;
        PadServer server(&model);
        server.setToken("testkey123456789");
        server.setCaptureCommand({});
        QVERIFY(server.listen(0));
        const quint16 port = server.port();
        const QByteArray upgrade = "GET /ws?k=testkey123456789 HTTP/1.1\r\nUpgrade: websocket\r\n"
                                   "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";

        QTcpSocket tablet;
        tablet.connectToHost(QHostAddress::LocalHost, port);
        QVERIFY(tablet.waitForConnected(2000));
        tablet.write(upgrade);
        QTRY_COMPARE_WITH_TIMEOUT(server.clientCount(), 1, 2000);

        // Turning HTTPS on drops the plain tablet, which must reconnect.
        server.setTls(m_tls);
        QTRY_COMPARE_WITH_TIMEOUT(server.clientCount(), 0, 2000);
        QVERIFY(server.isSecure());
        QVERIFY(plainRequest(port, "GET /pad HTTP/1.1\r\n\r\n").startsWith("HTTP/1.1 302"));

        server.setUnavailable();
        QVERIFY(server.pairingUrls().isEmpty());
        QVERIFY(plainRequest(port, "GET /pad HTTP/1.1\r\n\r\n").isEmpty());

        server.setPlain();
        QVERIFY(!server.isSecure());
        QVERIFY(plainRequest(port, "GET /pad HTTP/1.1\r\n\r\n").startsWith("HTTP/1.1 200"));
        QVERIFY(plainRequest(port, upgrade).startsWith("HTTP/1.1 101"));
    }

    void localAuthorityIssuesForLocalAddressesOnly()
    {
        QTemporaryDir dir;
        PadTls source(dir.filePath("config"), dir.filePath("state/local-ca"));
        QStringList addresses{"10.1.2.3"};
        source.setAddresses([&addresses] { return addresses; });
        QCOMPARE(source.mode(), PadTls::Mode::Plain);
        PadServer::Tls tls;
        QString error;
        QVERIFY(source.load(tls, error));
        QVERIFY(tls.hosts.isEmpty());

        QVERIFY2(source.createAuthority(error), qPrintable(error));
        QCOMPARE(source.mode(), PadTls::Mode::Local);
        QVERIFY(!(QFileInfo(dir.filePath("state/local-ca/ca-key.pem")).permissions() & QFile::ReadOther));
        QVERIFY2(source.load(tls, error), qPrintable(error));
        QCOMPARE(tls.hosts, addresses);
        QVERIFY(!tls.authority.isEmpty());
        const QSslCertificate authority(tls.authority, QSsl::Der);
        bool constrained = false;
        for (const auto &extension : authority.extensions())
            constrained = constrained || extension.oid() == "2.5.29.30";
        QVERIFY(constrained);

        // The same addresses keep the same certificate; a new one reissues it.
        const QSslCertificate first = tls.configuration.localCertificate();
        const QString before = source.signature();
        QVERIFY(source.load(tls, error));
        QCOMPARE(tls.configuration.localCertificate(), first);
        QCOMPARE(source.signature(), before);
        addresses = {"192.168.5.6", "10.1.2.3"};
        QVERIFY(source.signature() != before);
        QVERIFY2(source.load(tls, error), qPrintable(error));
        QVERIFY(tls.configuration.localCertificate() != first);
        QCOMPARE(tls.hosts, addresses);
        const auto names = tls.configuration.localCertificate().subjectAlternativeNames().values(QSsl::IpAddressEntry);
        QVERIFY(names.contains("192.168.5.6") && names.contains("10.1.2.3"));

        // A tablet that trusts only the authority accepts the pad.
        InkModel model;
        PadServer server(&model);
        server.setToken("testkey123456789");
        QVERIFY2(server.listen(0, tls), qPrintable(server.errorString()));
        QSslSocket socket;
        auto config = socket.sslConfiguration();
        config.setCaCertificates({authority});
        socket.setSslConfiguration(config);
        socket.setPeerVerifyMode(QSslSocket::VerifyPeer);
        socket.connectToHostEncrypted("127.0.0.1", server.port(), "10.1.2.3");
        QTRY_VERIFY_WITH_TIMEOUT(socket.isEncrypted(), 3000);

        // Even with its key, the authority can't vouch for a website.
        const QString ca = dir.filePath("state/local-ca");
        QVERIFY(runOpenssl(dir.path(), {"req", "-new", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                                        "-nodes", "-keyout", "site.key", "-out", "site.csr", "-subj", "/CN=example.com"}));
        write(dir.filePath("site.cnf"), "subjectAltName=DNS:example.com\n");
        QVERIFY(runOpenssl(dir.path(), {"x509", "-req", "-in", "site.csr", "-CA", ca + "/ca.pem", "-CAkey",
                                        ca + "/ca-key.pem", "-days", "1", "-extfile", "site.cnf", "-out", "site.pem"}));
        QByteArray output;
        QVERIFY(!runOpenssl(dir.path(), {"verify", "-CAfile", ca + "/ca.pem", "site.pem"}, &output));
        QVERIFY2(output.contains("permitted subtree violation"), output.constData());
        QVERIFY(runOpenssl(dir.path(), {"verify", "-CAfile", ca + "/ca.pem", ca + "/pad/cert.pem"}, &output));

        // A certificate of the owner's own always wins.
        QDir().mkpath(dir.filePath("config"));
        write(dir.filePath("config/host"), "pad.example\n");
        QCOMPARE(source.mode(), PadTls::Mode::Custom);
        QDir(dir.filePath("config")).removeRecursively();

        QVERIFY(source.removeAuthority(error));
        QCOMPARE(source.mode(), PadTls::Mode::Plain);
    }

    void padOverTlsRequiresTrustedIdentity()
    {
        InkModel model;
        PadServer server(&model);
        QTemporaryDir missing;
        QVERIFY(missing.isValid());
        PadServer::Tls invalid;
        QString error;
        QVERIFY(!PadServer::loadTls(missing.path(), invalid, error));
        QVERIFY(!server.listen(0, invalid));
        QVERIFY(!server.isListening());
        QVERIFY(server.pairingUrl().isEmpty());

        server.setToken("testkey123456789");
        QVERIFY2(server.listen(0, m_tls), qPrintable(server.errorString()));
        QVERIFY(server.isSecure());
        QCOMPARE(server.pairingUrls().size(), 1);
        const QUrl url(server.pairingUrl());
        QCOMPARE(url.scheme(), QString("https"));
        QCOMPARE(url.host(), m_tls.hosts.first());
        QCOMPARE(url.port(), int(server.port()));
        QVERIFY(!url.hasQuery());
        QCOMPARE(url.fragment(), QString("k=testkey123456789"));

        // Plain HTTP never gets the pad, only a way to HTTPS.
        const QByteArray page = plainRequest(server.port(), "GET /pad HTTP/1.1\r\nHost: 127.0.0.1:1\r\n\r\n");
        QVERIFY(page.startsWith("HTTP/1.1 302"));
        QVERIFY(!page.contains("pad.js"));

        for (bool trustCertificate : {false, true}) {
            QSslSocket socket;
            socket.setPeerVerifyMode(QSslSocket::VerifyPeer);
            if (trustCertificate)
                trustTestCertificate(socket);
            QSignalSpy encrypted(&socket, &QSslSocket::encrypted);
            QSignalSpy errors(&socket, &QSslSocket::peerVerifyError);
            // The trusted certificate covers 127.0.0.1 only.
            socket.connectToHostEncrypted(m_tls.hosts.first(), server.port(),
                                          trustCertificate ? QString("other.invalid") : m_tls.hosts.first());
            QTRY_VERIFY_WITH_TIMEOUT(!errors.isEmpty() &&
                                     socket.state() == QAbstractSocket::UnconnectedState, 2000);
            QVERIFY(encrypted.isEmpty());
        }
    }

    void serverServesThePadAndGuardsTheSocket()
    {
        InkModel model;
        PadServer server(&model);
        server.setToken("testkey123456789");
        server.setCaptureCommand({});
        QVERIFY2(server.listen(0, m_tls), qPrintable(server.errorString()));

        auto request = [&](const QByteArray &head) {
            QSslSocket socket;
            connectTls(socket, server);
            QElapsedTimer clock;
            clock.start();
            while (clock.elapsed() < 2000 && !socket.isEncrypted())
                QTest::qWait(10);
            if (!socket.isEncrypted())
                return QByteArray();
            socket.write(head);
            QByteArray reply;
            clock.restart();
            while (clock.elapsed() < 2000 && socket.state() != QAbstractSocket::UnconnectedState) {
                QTest::qWait(10);
                reply += socket.readAll();
            }
            return reply + socket.readAll();
        };

        const QByteArray page = request("GET /pad?k=x HTTP/1.1\r\nHost: pad\r\n\r\n");
        QVERIFY(page.startsWith("HTTP/1.1 200"));
        QVERIFY(page.contains("pad.js"));
        QVERIFY(request("GET /icon.png HTTP/1.1\r\n\r\n").contains("\x89PNG"));
        QVERIFY(request("GET /nope HTTP/1.1\r\n\r\n").startsWith("HTTP/1.1 404"));
        const QByteArray upgrade = "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
        QVERIFY(request("GET /ws?k=wrongkey12345678 HTTP/1.1\r\n" + upgrade).startsWith("HTTP/1.1 403"));
        QVERIFY(request("GET /ws HTTP/1.1\r\n" + upgrade).startsWith("HTTP/1.1 403"));
    }

    void padStrokesReachTheModel()
    {
        InkModel model;
        PadServer server(&model);
        server.setToken("testkey123456789");
        server.setCaptureCommand({});
        QVERIFY2(server.listen(0, m_tls), qPrintable(server.errorString()));

        QSslSocket socket;
        connectTls(socket, server);
        QTRY_VERIFY_WITH_TIMEOUT(socket.isEncrypted(), 2000);
        socket.write("GET /ws?k=testkey123456789 HTTP/1.1\r\nHost: pad\r\nUpgrade: websocket\r\n"
                     "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
        QByteArray received;
        QTRY_VERIFY_WITH_TIMEOUT((received += socket.readAll()).contains("\"t\":\"state\""), 2000);
        QVERIFY(received.startsWith("HTTP/1.1 101"));
        QVERIFY(received.contains("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
        received.clear();
        QCOMPARE(server.clientCount(), 1);

        auto send = [&](const QJsonObject &message) {
            socket.write(clientFrame(WebSocket::Text, QJsonDocument(message).toJson(QJsonDocument::Compact)));
        };
        send({{"t", "begin"}, {"stroke", QJsonObject{{"id", "1"}, {"tool", "pen"}, {"color", "#30d158"},
                                                     {"pts", QJsonArray{QJsonArray{0.1, 0.1, 0.5}}}}}});
        send({{"t", "move"}, {"id", "1"}, {"pts", QJsonArray{QJsonArray{0.2, 0.2, 0.6}, QJsonArray{0.3, 0.3, 0.7}}}});
        send({{"t", "end"}, {"id", "1"}});
        QTRY_COMPARE_WITH_TIMEOUT(model.strokes().size(), 1, 2000);
        QCOMPARE(model.strokes().first()->id, QString("c1:1"));
        QCOMPARE(model.strokes().first()->pts.size(), 3);
        QTRY_VERIFY_WITH_TIMEOUT((received += socket.readAll()).contains("\"t\":\"add\""), 2000);
        // The add carries the ink version frames must reach to show it.
        QVERIFY(QRegularExpression("\"v\":[1-9]").match(QString::fromUtf8(received)).hasMatch());

        send({{"t", "undo"}});
        QTRY_VERIFY_WITH_TIMEOUT(model.isEmpty(), 2000);
        send({{"t", "board"}, {"board", "dark"}});
        QTRY_COMPARE_WITH_TIMEOUT(model.board(), QString("dark"), 2000);

        // Half a stroke, then the tablet drops off the network.
        send({{"t", "begin"}, {"stroke", QJsonObject{{"id", "2"}, {"tool", "pen"}, {"pts", QJsonArray{QJsonArray{0.5, 0.5}}}}}});
        QTRY_COMPARE_WITH_TIMEOUT(model.liveStrokes().size(), 1, 2000);
        socket.abort();
        QTRY_COMPARE_WITH_TIMEOUT(server.clientCount(), 0, 2000);
        QVERIFY(model.liveStrokes().isEmpty());
    }

    void mirrorSendsFrames()
    {
        QTemporaryDir dir;
        const QString fake = dir.filePath("grim");
        QFile script(fake);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\nprintf 'JPEGDATA'\n");
        script.close();
        QVERIFY(QFile::setPermissions(fake, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        InkModel model;
        PadServer server(&model);
        server.setToken("testkey123456789");
        server.setCaptureCommand(fake);
        QVERIFY2(server.listen(0, m_tls), qPrintable(server.errorString()));
        QSslSocket socket;
        connectTls(socket, server);
        QTRY_VERIFY_WITH_TIMEOUT(socket.isEncrypted(), 2000);
        socket.write("GET /ws?k=testkey123456789 HTTP/1.1\r\nUpgrade: websocket\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
        socket.write(clientFrame(WebSocket::Text, R"({"t":"mirror","on":true})"));
        QByteArray received;
        QTRY_VERIFY_WITH_TIMEOUT((received += socket.readAll()).contains(QByteArray("\x82\x0c", 2)), 3000);
        QVERIFY(received.contains("JPEGDATA"));
    }

    void tidyLevelsAndEvensALine()
    {
        // Four words drifting uphill at 6 degrees, in uneven sizes.
        Pen pen{-6 * M_PI / 180, {200, 500}};
        const double sizes[] = {24, 30, 20, 27};
        QList<StrokePtr> pending;
        double x = 200;
        for (int w = 0; w < 4; ++w) {
            pending += word(pen, w, x, 500, sizes[w], 0.05 * (w % 2), 4, w == 2);
            x += 4 * 0.8 * sizes[w] + 1.6 * 24;
        }
        auto measureAll = [](const QList<StrokePtr> &strokes) {
            QVector<double> bases, heights;
            for (int w = 0; w < 4; ++w) {
                const auto m = measure(strokes, QString("w%1-").arg(w));
                bases.append(m.base);
                heights.append(m.size);
            }
            return std::make_pair(bases, heights);
        };
        const auto [basesBefore, sizesBefore] = measureAll(pending);
        const auto result = Tidy::arrange(pending, {}, screenAspect);
        QCOMPARE(result.size(), pending.size());
        for (int i = 0; i < result.size(); ++i)
            QCOMPARE(result[i]->id, pending[i]->id);
        const auto [basesAfter, sizesAfter] = measureAll(result);

        QVERIFY2(spread(basesBefore) > 30, qPrintable(QString::number(spread(basesBefore))));
        QVERIFY2(spread(basesAfter) < 2.5, qPrintable(QString::number(spread(basesAfter))));
        QVERIFY2(spread(sizesAfter) < spread(sizesBefore) / 2, qPrintable(QString::number(spread(sizesAfter))));

        // The dot over the i stays over its word.
        auto dotOffset = [](const QList<StrokePtr> &strokes) {
            StrokePtr dot;
            for (const auto &s : strokes)
                if (s->id == "w2-dot")
                    dot = s;
            const auto m = measure(strokes, "w2-");
            return QPointF(dot->pts.first().x * screenW - m.left, m.base - dot->pts.first().y * screenH) / m.size;
        };
        const QPointF before = dotOffset(pending), after = dotOffset(result);
        QVERIFY2(std::abs(before.x() - after.x()) < 0.6 && std::abs(before.y() - after.y()) < 0.6,
                 qPrintable(QString("%1,%2 -> %3,%4").arg(before.x()).arg(before.y()).arg(after.x()).arg(after.y())));

        // Words never run into each other.
        for (int w = 1; w < 4; ++w)
            QVERIFY(measure(result, QString("w%1-").arg(w)).left > measure(result, QString("w%1-").arg(w - 1)).right);
    }

    void tidyKeepsLinesApart()
    {
        // Two lines of three words, the second one written a line lower.
        Pen pen{-3 * M_PI / 180, {200, 500}};
        QList<StrokePtr> pending;
        for (int w = 0; w < 3; ++w) {
            pending += word(pen, w, 200 + w * 110, 500, 25, 0);
            pending += word(pen, w + 3, 200 + w * 110, 565, 25, 0);
        }
        const auto result = Tidy::arrange(pending, {}, screenAspect);
        QVector<double> first, second;
        for (int w = 0; w < 3; ++w) {
            first.append(measure(result, QString("w%1-").arg(w)).base);
            second.append(measure(result, QString("w%1-").arg(w + 3)).base);
        }
        QVERIFY(spread(first) < 2.5 && spread(second) < 2.5);
        QVERIFY2(std::abs((second[0] - first[0]) - 65) < 8, qPrintable(QString::number(second[0] - first[0])));
    }

    void tidyEvensSlant()
    {
        Pen pen;
        QList<StrokePtr> pending;
        const double slants[] = {0.0, 0.35, 0.0};
        for (int w = 0; w < 3; ++w)
            pending += word(pen, w, 200 + w * 150, 500, 25, slants[w]);
        const auto result = Tidy::arrange(pending, {}, screenAspect);
        // The leaning word's stem is pushed most of the way upright.
        auto lean = [](const QList<StrokePtr> &strokes) {
            for (const auto &s : strokes)
                if (s->id == "w1-1") {
                    const auto &top = s->pts.last(), &foot = s->pts[25];
                    return (top.x - foot.x) * screenW / ((foot.y - top.y) * screenH);
                }
            return 0.0;
        };
        QVERIFY2(lean(result) < lean(pending) - 0.15, qPrintable(QString("%1 -> %2").arg(lean(pending)).arg(lean(result))));
    }

    void tidyLeavesDrawingsAndLoneWordsAlone()
    {
        Pen pen;
        QList<StrokePtr> pending = word(pen, 0, 200, 500, 25, 0);
        // A lone word has nothing to line up with.
        auto result = Tidy::arrange(pending, {}, screenAspect);
        for (int i = 0; i < pending.size(); ++i)
            QVERIFY(result[i] == pending[i]);

        // A big circle among words is a drawing.
        QVector<QPointF> circle;
        for (int k = 0; k <= 48; ++k)
            circle.append({900 + 200 * std::cos(2 * M_PI * k / 48), 480 + 200 * std::sin(2 * M_PI * k / 48)});
        pending += word(Pen{0.05, {200, 500}}, 1, 360, 500, 25, 0);
        pending.append(pen.make("drawing", circle));
        result = Tidy::arrange(pending, {}, screenAspect);
        QVERIFY(result.last() == pending.last());
        QVERIFY(result.first() != pending.first() || result[5] != pending[5]);

        // A highlighter is never moved.
        pending.last()->tool = "highlighter";
        QVERIFY(Tidy::arrange(pending, {}, screenAspect).last() == pending.last());
    }

    void tidyContinuesALine()
    {
        Pen pen;
        const QList<StrokePtr> earlier = word(pen, 0, 200, 500, 25, 0);
        // The next word lands a little high and a little big.
        const QList<StrokePtr> next = word(pen, 1, 330, 488, 29, 0);
        const auto result = Tidy::arrange(next, earlier, screenAspect);
        const auto target = measure(earlier, "w0-"), after = measure(result, "w1-");
        QVERIFY2(std::abs(after.base - target.base) < 2, qPrintable(QString("%1 vs %2").arg(after.base).arg(target.base)));
        QVERIFY2(std::abs(after.size - target.size) < 2, qPrintable(QString("%1 vs %2").arg(after.size).arg(target.size)));
    }

    void stabilizerSmoothsTremorAndReachesTheEnd()
    {
        Tidy::Stabilizer steady(screenAspect);
        auto at = [](double px, double py) { return InkPoint{px / screenW, py / screenH, 0.5}; };
        steady.start(at(100, 500));
        QVector<InkPoint> out;
        for (int k = 1; k <= 200; ++k)
            out += steady.add(at(100 + k * 2, 500 + ((k % 2) ? 1.5 : -1.5)));  // tremor of 3 px
        out += steady.finish();
        QVERIFY(out.size() > 50);
        double worst = 0;
        for (int k = 0; k < out.size() - 1; ++k)
            worst = std::max(worst, std::abs(out[k].y * screenH - 500));
        QVERIFY2(worst < 0.8, qPrintable(QString::number(worst)));
        QCOMPARE(out.last().x * screenW, 500.0);
    }

    void tidierRunsAfterAPauseAndUndoes()
    {
        InkModel model;
        model.setAspect(screenAspect);
        Tidier tidier(&model);
        QList<StrokePtr> written;
        Pen pen{-6 * M_PI / 180, {200, 500}};
        for (int w = 0; w < 3; ++w)
            written += word(pen, w, 200 + w * 130, 500, 25, 0);
        auto write = [&] {
            for (const auto &stroke : written) {
                auto copy = StrokePtr::create(*stroke);
                const auto pts = copy->pts;
                copy->pts = {pts.first()};
                QVERIFY(model.begin(copy));
                model.extend(copy->id, pts.mid(1));
                model.end(copy->id, 0);
            }
        };
        // Off: nothing moves.
        write();
        tidier.tidyNow();
        QCOMPARE(measure(model.strokes(), "w0-").base, measure(written, "w0-").base);
        model.clear();

        model.setNeat(true);
        write();
        QSignalSpy reset(&model, &InkModel::reset);
        QTRY_COMPARE_WITH_TIMEOUT(reset.size(), 1, Tidier::pauseMs + 1000);
        QVector<double> bases;
        for (int w = 0; w < 3; ++w)
            bases.append(measure(model.strokes(), QString("w%1-").arg(w)).base);
        QVERIFY(spread(bases) < 2.5);
        // Undo brings back the writing as it was drawn.
        model.undo();
        QCOMPARE(measure(model.strokes(), "w2-").base, measure(written, "w2-").base);
        QCOMPARE(model.strokes().size(), written.size());
    }

    void themeFallsBack()
    {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QString("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QString("black"));
    }

    void themeReadsAccent()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        QFile colors(dir.path() + "/theme/colors.toml");
        QVERIFY(colors.open(QIODevice::WriteOnly));
        colors.write("accent = \"#112233\"\n");
        colors.close();

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QString("#112233"));
        QCOMPARE(theme.accentForeground(), QString("white"));
    }

    void themeFollowsHyprlandRounding()
    {
        QTemporaryDir dir;
        const QString response = dir.filePath("response.json"), command = dir.filePath("hyprctl");
        auto write = [](const QString &path, const QByteArray &data) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
        };
        QVERIFY(write(command, "#!/bin/sh\ncat '" + response.toUtf8() + "'\n"));
        QVERIFY(QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(write(response, "{\"int\":0}"));

        Theme theme(dir.path(), nullptr, command);
        QCOMPARE(theme.radius(), 0);
        QVERIFY(write(response, "{\"int\":6}"));
        QTRY_COMPARE(theme.radius(), 6);
    }

    void translatorFallsBackToEnglish()
    {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "pt-BR\n");
        write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})");
        write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})");

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorPicksPluralForms()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "ru\n");
        write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"}})");
        write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})");

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        QCOMPARE(Translator::pluralCategory("ar", 11), QString("many"));
        QCOMPARE(Translator::pluralCategory("ja", 1), QString("other"));
    }

private:
    static void write(const QString &path, const QByteArray &contents)
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(contents);
    }
};

QTEST_MAIN(OmaInkTests)
#include "omaink_tests.moc"
