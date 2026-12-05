#pragma once

#include "padserver.h"

#include <QString>
#include <QStringList>
#include <functional>

// Decides how the tablet pad is served and finds its certificate.
//
// - Custom: the owner put a certificate in the config folder, from Tailscale,
//   Let's Encrypt or their own CA. It wins whenever any of its files exist.
// - Local: `omaink pad trust` made OmaInk's own certificate authority, which
//   issues certificates for this computer's local addresses, again whenever
//   they change.
// - Plain: neither, so the pad uses plain HTTP.
class PadTls {
public:
    enum class Mode { Plain, Custom, Local };

    PadTls(const QString &customDirectory, const QString &localDirectory);
    // ~/.config/omaink/pad-tls and ~/.local/state/omaink/local-ca.
    static PadTls standard();

    Mode mode() const;
    QString customDirectory() const { return m_custom; }
    QString localDirectory() const { return m_local; }

    // Loads the certificate for the current mode. In local mode it first
    // issues a new one if the addresses changed or it expires within 30 days.
    bool load(PadServer::Tls &tls, QString &error);
    // Changes whenever load() would give a different answer, so a running
    // copy can pick up renewals, new addresses and mode changes cheaply.
    QString signature() const;

    bool createAuthority(QString &error);
    bool removeAuthority(QString &error);
    QByteArray authority() const;

    // Home, office and Tailscale addresses (10/8, 172.16/12, 192.168/16,
    // 100.64/10), the only ones the local authority may vouch for.
    static QStringList localAddresses();
    // For tests.
    void setAddresses(std::function<QStringList()> addresses) { m_addresses = std::move(addresses); }

private:
    QString leafDirectory() const;
    bool leafCovers(const QStringList &addresses) const;
    bool issueLeaf(const QStringList &addresses, QString &error);

    QString m_custom;
    QString m_local;
    std::function<QStringList()> m_addresses = &PadTls::localAddresses;
};
