#include "padtls.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QProcess>
#include <QRandomGenerator>
#include <QSslCertificate>
#include <QSslCertificateExtension>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTemporaryDir>

namespace {

// The local authority may only vouch for these, which iOS, browsers and
// OpenSSL enforce. The one DNS subtree, .invalid, can never resolve, so no
// website can be impersonated with it even if its key were stolen.
const char *nameConstraints =
    "critical,permitted;IP:10.0.0.0/255.0.0.0,permitted;IP:172.16.0.0/255.240.0.0,"
    "permitted;IP:192.168.0.0/255.255.0.0,permitted;IP:100.64.0.0/255.192.0.0,permitted;DNS:invalid";

bool isLocal(const QHostAddress &address) {
    const quint32 ip = address.toIPv4Address();
    return (ip >> 24) == 10 || (ip >> 20) == (172u << 4 | 1) || (ip >> 16) == (192u << 8 | 168) ||
           (ip >> 22) == (100u << 2 | 1);
}

QString tr(const char *text) { return QCoreApplication::translate("PadTls", text); }

bool run(const QString &directory, const QStringList &arguments, QString &error) {
    const QString openssl = QStandardPaths::findExecutable("openssl");
    if (openssl.isEmpty()) {
        error = tr("OmaInk's own certificate needs the openssl command.");
        return false;
    }
    QProcess process;
    process.setWorkingDirectory(directory);
    process.start(openssl, arguments);
    if (!process.waitForFinished(20000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        error = tr("openssl failed: %1").arg(QString::fromLocal8Bit(process.readAllStandardError()).trimmed());
        return false;
    }
    return true;
}

bool writeFile(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(contents) == contents.size();
}

QString stamp(const QString &path) {
    const QFileInfo info(path);
    return info.exists() ? QString("%1:%2").arg(info.lastModified().toMSecsSinceEpoch()).arg(info.size()) : "-";
}

} // namespace

PadTls::PadTls(const QString &customDirectory, const QString &localDirectory)
    : m_custom(customDirectory), m_local(localDirectory) {}

PadTls PadTls::standard() {
    QString state = qEnvironmentVariable("XDG_STATE_HOME");
    if (state.isEmpty())
        state = QDir::homePath() + "/.local/state";
    return PadTls(QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/omaink/pad-tls",
                  state + "/omaink/local-ca");
}

PadTls::Mode PadTls::mode() const {
    if (PadServer::tlsConfigured(m_custom))
        return Mode::Custom;
    if (QFileInfo::exists(m_local + "/ca.pem") && QFileInfo::exists(m_local + "/ca-key.pem"))
        return Mode::Local;
    return Mode::Plain;
}

QString PadTls::leafDirectory() const { return m_local + "/pad"; }

QStringList PadTls::localAddresses() {
    QStringList addresses;
    for (const auto &address : PadServer::addresses())
        if (isLocal(QHostAddress(address)))
            addresses.append(address);
    return addresses;
}

QString PadTls::signature() const {
    switch (mode()) {
    case Mode::Plain:
        return "plain";
    case Mode::Custom:
        return "custom " + stamp(m_custom + "/host") + " " + stamp(m_custom + "/cert.pem") + " " +
               stamp(m_custom + "/key.pem");
    case Mode::Local:
        // The date makes it look again each day, for renewal.
        return "local " + stamp(m_local + "/ca.pem") + " " + stamp(leafDirectory() + "/cert.pem") + " " +
               m_addresses().join(',') + " " + QDate::currentDate().toString(Qt::ISODate);
    }
    return {};
}

QByteArray PadTls::authority() const {
    QFile file(m_local + "/ca.pem");
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const auto certificates = QSslCertificate::fromData(file.readAll());
    return certificates.isEmpty() ? QByteArray() : certificates.first().toDer();
}

bool PadTls::createAuthority(QString &error) {
    if (mode() == Mode::Local)
        return true;
    QDir().mkpath(m_local);
    QFile::setPermissions(m_local, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    QTemporaryDir work(m_local + "/.new-XXXXXX");
    if (!work.isValid()) {
        error = tr("Can't write to %1.").arg(m_local);
        return false;
    }
    // A random suffix tells this computer's authority apart from one made
    // earlier or elsewhere, in the iPad's list of profiles.
    const QString name = QString("OmaInk %1 %2")
                             .arg(QSysInfo::machineHostName())
                             .arg(QRandomGenerator::system()->generate() & 0xffff, 4, 16, QChar('0'));
    if (!run(work.path(), {"req", "-x509", "-new", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                           "-nodes", "-sha256", "-days", "3650", "-keyout", "ca-key.pem", "-out", "ca.pem",
                           "-subj", "/O=OmaInk/CN=" + name,
                           "-addext", "basicConstraints=critical,CA:TRUE,pathlen:0",
                           "-addext", "keyUsage=critical,keyCertSign,cRLSign",
                           "-addext", QString("nameConstraints=") + nameConstraints},
             error))
        return false;
    QFile::setPermissions(work.filePath("ca-key.pem"), QFile::ReadOwner | QFile::WriteOwner);
    // The key goes in last, so a half-made authority never counts as made.
    if (!QFile::rename(work.filePath("ca.pem"), m_local + "/ca.pem") ||
        !QFile::rename(work.filePath("ca-key.pem"), m_local + "/ca-key.pem")) {
        QFile::remove(m_local + "/ca.pem");
        error = tr("Can't write to %1.").arg(m_local);
        return false;
    }
    return true;
}

bool PadTls::removeAuthority(QString &error) {
    QDir dir(m_local);
    if (dir.exists() && !dir.removeRecursively()) {
        error = tr("Can't remove %1.").arg(m_local);
        return false;
    }
    return true;
}

bool PadTls::leafCovers(const QStringList &addresses) const {
    QFile file(leafDirectory() + "/cert.pem");
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const auto chain = QSslCertificate::fromData(file.readAll());
    if (chain.isEmpty())
        return false;
    const QSslCertificate &leaf = chain.first();
    QFile ca(m_local + "/ca.pem");
    const auto authorities = ca.open(QIODevice::ReadOnly) ? QSslCertificate::fromData(ca.readAll()) : QList<QSslCertificate>();
    if (authorities.isEmpty() || leaf.issuerDisplayName() != authorities.first().subjectDisplayName() ||
        leaf.expiryDate() < QDateTime::currentDateTimeUtc().addDays(30))
        return false;
    const auto covered = leaf.subjectAlternativeNames().values(QSsl::IpAddressEntry);
    for (const auto &address : addresses)
        if (!covered.contains(address))
            return false;
    return true;
}

bool PadTls::issueLeaf(const QStringList &addresses, QString &error) {
    QTemporaryDir work(m_local + "/.new-XXXXXX");
    if (!work.isValid()) {
        error = tr("Can't write to %1.").arg(m_local);
        return false;
    }
    QStringList names;
    for (const auto &address : addresses)
        names.append("IP:" + address);
    // iOS wants a SAN, serverAuth and at most 825 days; 397 suits everyone.
    const QByteArray extensions = "basicConstraints=critical,CA:FALSE\n"
                                  "keyUsage=critical,digitalSignature\n"
                                  "extendedKeyUsage=serverAuth\n"
                                  "subjectKeyIdentifier=hash\n"
                                  "authorityKeyIdentifier=keyid\n"
                                  "subjectAltName=" + names.join(',').toLatin1() + "\n";
    const QString serial = "0x" + QString::number(QRandomGenerator::system()->generate64() >> 1, 16);
    if (!writeFile(work.filePath("extensions.cnf"), extensions)) {
        error = tr("Can't write to %1.").arg(m_local);
        return false;
    }
    if (!run(work.path(), {"req", "-new", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
                           "-keyout", "key.pem", "-out", "pad.csr", "-subj", "/O=OmaInk"},
             error) ||
        !run(work.path(), {"x509", "-req", "-in", "pad.csr", "-CA", m_local + "/ca.pem", "-CAkey",
                           m_local + "/ca-key.pem", "-set_serial", serial, "-days", "397", "-sha256",
                           "-extfile", "extensions.cnf", "-out", "cert.pem"},
             error))
        return false;
    if (!writeFile(work.filePath("host"), addresses.join('\n').toLatin1() + "\n")) {
        error = tr("Can't write to %1.").arg(m_local);
        return false;
    }
    QFile::setPermissions(work.filePath("key.pem"), QFile::ReadOwner | QFile::WriteOwner);
    QFile::remove(work.filePath("pad.csr"));
    QFile::remove(work.filePath("extensions.cnf"));
    // Swaps the whole folder, so a running copy never reads a mixed set.
    const QString old = leafDirectory() + ".old";
    QDir(old).removeRecursively();
    QDir().rename(leafDirectory(), old);
    if (!QDir().rename(work.path(), leafDirectory())) {
        QDir().rename(old, leafDirectory());
        error = tr("Can't write to %1.").arg(m_local);
        return false;
    }
    work.setAutoRemove(false);
    QDir(old).removeRecursively();
    return true;
}

bool PadTls::load(PadServer::Tls &tls, QString &error) {
    switch (mode()) {
    case Mode::Plain:
        tls = {};
        return true;
    case Mode::Custom:
        return PadServer::loadTls(m_custom, tls, error);
    case Mode::Local:
        break;
    }
    const QStringList addresses = m_addresses();
    if (addresses.isEmpty() && !QFileInfo::exists(leafDirectory() + "/cert.pem")) {
        error = tr("This computer has no home or office network address for a certificate.");
        return false;
    }
    if (!addresses.isEmpty() && !leafCovers(addresses) && !issueLeaf(addresses, error))
        return false;
    if (!PadServer::loadTls(leafDirectory(), tls, error))
        return false;
    // The addresses the computer has now come first, in its own order.
    if (!addresses.isEmpty())
        tls.hosts = addresses;
    tls.authority = authority();
    return true;
}
