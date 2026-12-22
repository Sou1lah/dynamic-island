#pragma once

#include <QDateTime>
#include <QObject>
#include <QUrl>
#include <functional>
#include <qqmlintegration.h>

class QNetworkAccessManager;
class QTcpServer;
class QTimer;

// Liked Songs on Spotify. Players can't do this over MPRIS, so it asks Spotify's Web API, signed in
// through the browser with the user's own app (Client ID). Nothing is sent before that sign-in.
class SpotifyLibrary : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(QString clientId READ clientId WRITE setClientId NOTIFY clientIdChanged)
    Q_PROPERTY(bool connected READ connected NOTIFY connectedChanged)
    Q_PROPERTY(bool connecting READ connecting NOTIFY connectedChanged)
    // Whether the song Spotify is playing is in Liked Songs. canLike: it can be (an advert can't).
    Q_PROPERTY(bool canLike READ canLike NOTIFY changed)
    Q_PROPERTY(bool liked READ liked NOTIFY changed)
    // What went wrong last, in words for the settings page; "" when nothing did.
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)

public:
    explicit SpotifyLibrary(QObject *parent = nullptr);
    // Other addresses and token file, and no player to listen to: for tests.
    SpotifyLibrary(const QString &tokenFile, const QUrl &accounts, const QUrl &api, QObject *parent = nullptr);

    // "spotify:track:..." for an MPRIS track id of Spotify's, or "" for anything else.
    static QString trackUri(const QString &mprisId);

    QString clientId() const { return m_clientId; }
    void setClientId(const QString &id);
    bool connected() const { return !m_refreshToken.isEmpty(); }
    bool connecting() const { return m_server != nullptr; }
    bool canLike() const { return !m_uri.isEmpty(); }
    bool liked() const { return m_liked; }
    QString error() const { return m_error; }

    // Opens Spotify's sign-in page in the browser.
    Q_INVOKABLE void signIn();
    // Forgets the sign-in on this computer.
    Q_INVOKABLE void signOut();
    Q_INVOKABLE void toggle();
    void setTrack(const QString &uri);
    QUrl beginSignIn();

Q_SIGNALS:
    void clientIdChanged();
    void connectedChanged();
    void changed();
    void errorChanged();

private Q_SLOTS:
    void onPlayerChanged(const QString &iface, const QVariantMap &values, const QStringList &invalidated);

private:
    using Done = std::function<void(int status, const QByteArray &body)>;
    void load();
    void save();
    void setError(const QString &text);
    void stopListening();
    void onBrowser();
    void readTrack();
    void check();
    void askToken(const QList<QPair<QString, QString>> &form, std::function<void(bool)> done);
    void call(const QByteArray &verb, const QString &path, const QString &uri, Done done, bool retried = false);
    QString explain(int status) const;

    QString m_tokenFile;
    QUrl m_accounts;
    QUrl m_api;
    QNetworkAccessManager *m_net;
    QTcpServer *m_server = nullptr;
    QTimer *m_giveUp;
    QString m_clientId;
    QString m_refreshToken;
    QString m_accessToken;
    QDateTime m_expires;
    QString m_verifier;
    QString m_state;
    QString m_redirect;
    QString m_uri;
    bool m_liked = false;
    // Goes up with every song and every click, so a late answer to an older question is dropped.
    int m_generation = 0;
    QString m_error;
};
