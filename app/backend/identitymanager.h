#pragma once

#include <QSslConfiguration>
#include <QSslCertificate>
#include <QSslKey>
#include <QSettings>

class IdentityManager
{
public:
    QString
    getUniqueId();

    QByteArray
    getCertificate();

    QByteArray
    getPrivateKey();

    QSslConfiguration
    getSslConfig();

    static
    IdentityManager*
    get();

    /// Makes this process act as an additional screen of the paired client. Call it before get().
    static
    void
    useScreen(int index);

    /// Certificate of an additional screen, created if needed. The paired client registers it with the host.
    static
    QByteArray
    getScreenCertificate(int index);

private:
    explicit IdentityManager(int screen);

    /// Settings key, separate for each additional screen
    QString
    key(const char* name) const;

    QSslCertificate
    getSslCertificate();

    QSslKey
    getSslKey();

    void
    createCredentials(QSettings& settings);

    int m_Screen;

    // Initialized in constructor
    QByteArray m_CachedPrivateKey;
    QByteArray m_CachedPemCert;

    // Lazy initialized
    QString m_CachedUniqueId;
    QSslCertificate m_CachedSslCert;
    QSslKey m_CachedSslKey;

    static IdentityManager* s_Im;
    static int s_Screen;
};
