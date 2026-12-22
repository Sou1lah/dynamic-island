#include "spotifylibrary.h"

#include <QCryptographicHash>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusArgument>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrlQuery>

namespace
{
const QString kService = QStringLiteral("org.mpris.MediaPlayer2.spotify");
const QString kPath = QStringLiteral("/org/mpris/MediaPlayer2");
const QString kPlayer = QStringLiteral("org.mpris.MediaPlayer2.Player");
const QString kProperties = QStringLiteral("org.freedesktop.DBus.Properties");

QString randomText()
{
    QByteArray bytes(48, Qt::Uninitialized);
    for (char &c : bytes)
        c = char(QRandomGenerator::system()->bounded(256));
    return QString::fromLatin1(bytes.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

QString trackIn(const QVariant &metadata)
{
    const QVariant id = qdbus_cast<QVariantMap>(metadata).value(QStringLiteral("mpris:trackid"));
    // The spec says object path; Spotify sends text.
    const QString text = id.canConvert<QDBusObjectPath>() ? id.value<QDBusObjectPath>().path() : id.toString();
    return SpotifyLibrary::trackUri(text);
}
}

SpotifyLibrary::SpotifyLibrary(QObject *parent)
    : SpotifyLibrary(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + QStringLiteral("/dynamic-island-spotify.json"),
                     QUrl(QStringLiteral("https://accounts.spotify.com")), QUrl(QStringLiteral("https://api.spotify.com")), parent)
{
    QDBusConnection::sessionBus().connect(kService, kPath, kProperties, QStringLiteral("PropertiesChanged"), this,
                                          SLOT(onPlayerChanged(QString, QVariantMap, QStringList)));
    readTrack();
}

SpotifyLibrary::SpotifyLibrary(const QString &tokenFile, const QUrl &accounts, const QUrl &api, QObject *parent)
    : QObject(parent)
    , m_tokenFile(tokenFile)
    , m_accounts(accounts)
    , m_api(api)
    , m_net(new QNetworkAccessManager(this))
    , m_giveUp(new QTimer(this))
{
    m_net->setTransferTimeout(15000);
    m_giveUp->setSingleShot(true);
    m_giveUp->setInterval(5 * 60 * 1000);
    connect(m_giveUp, &QTimer::timeout, this, [this] {
        stopListening();
        setError(QStringLiteral("The sign-in took too long. Try again."));
    });
    load();
}

QString SpotifyLibrary::trackUri(const QString &mprisId)
{
    static const QRegularExpression id(QStringLiteral("^(?:/com/spotify/track/|spotify:track:)([A-Za-z0-9]+)$"));
    const auto match = id.match(mprisId);
    return match.hasMatch() ? QStringLiteral("spotify:track:") + match.captured(1) : QString();
}

void SpotifyLibrary::load()
{
    QFile file(m_tokenFile);
    if (file.open(QIODevice::ReadOnly))
        m_refreshToken = QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("refresh_token")).toString();
}

void SpotifyLibrary::save()
{
    if (m_refreshToken.isEmpty()) {
        QFile::remove(m_tokenFile);
        return;
    }
    QDir().mkpath(QFileInfo(m_tokenFile).path());
    QSaveFile file(m_tokenFile);
    if (!file.open(QIODevice::WriteOnly))
        return;
    // As good as a password for Liked Songs, so closed to others before anything is written.
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    file.write(QJsonDocument(QJsonObject{{QStringLiteral("refresh_token"), m_refreshToken}}).toJson());
    file.commit();
}

void SpotifyLibrary::setError(const QString &text)
{
    if (text == m_error)
        return;
    m_error = text;
    Q_EMIT errorChanged();
}

void SpotifyLibrary::setClientId(const QString &id)
{
    if (id == m_clientId)
        return;
    // A sign-in belongs to one app; the first value is only the saved setting being read.
    const bool other = !m_clientId.isEmpty();
    m_clientId = id;
    Q_EMIT clientIdChanged();
    if (other && connected())
        signOut();
    else
        check();
}

QUrl SpotifyLibrary::beginSignIn()
{
    stopListening();
    setError(QString());
    m_server = new QTcpServer(this);
    if (m_clientId.isEmpty() || !m_server->listen(QHostAddress::LocalHost)) {
        setError(m_clientId.isEmpty() ? QStringLiteral("Paste your Client ID first.") : QStringLiteral("Could not wait for the browser's answer."));
        stopListening();
        return QUrl();
    }
    connect(m_server, &QTcpServer::newConnection, this, &SpotifyLibrary::onBrowser);
    m_giveUp->start();
    m_verifier = randomText();
    m_state = randomText();
    // Spotify takes any port here as long as the path is the registered one.
    m_redirect = QStringLiteral("http://127.0.0.1:%1/callback").arg(m_server->serverPort());
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("client_id"), m_clientId);
    query.addQueryItem(QStringLiteral("response_type"), QStringLiteral("code"));
    query.addQueryItem(QStringLiteral("redirect_uri"), QString::fromLatin1(QUrl::toPercentEncoding(m_redirect)));
    query.addQueryItem(QStringLiteral("scope"), QStringLiteral("user-library-read%20user-library-modify"));
    query.addQueryItem(QStringLiteral("state"), m_state);
    query.addQueryItem(QStringLiteral("code_challenge_method"), QStringLiteral("S256"));
    query.addQueryItem(QStringLiteral("code_challenge"),
                       QString::fromLatin1(QCryptographicHash::hash(m_verifier.toLatin1(), QCryptographicHash::Sha256)
                                               .toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals)));
    QUrl url = m_accounts;
    url.setPath(QStringLiteral("/authorize"));
    url.setQuery(query);
    Q_EMIT connectedChanged();
    return url;
}

void SpotifyLibrary::signIn()
{
    const QUrl url = beginSignIn();
    if (url.isValid() && !url.isEmpty())
        QDesktopServices::openUrl(url);
}

void SpotifyLibrary::stopListening()
{
    m_giveUp->stop();
    if (!m_server)
        return;
    m_server->close();
    m_server->deleteLater();
    m_server = nullptr;
    Q_EMIT connectedChanged();
}

void SpotifyLibrary::onBrowser()
{
    QTcpSocket *socket = m_server->nextPendingConnection();
    connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
        if (!socket->canReadLine() && socket->bytesAvailable() < 8192)
            return;
        const QList<QByteArray> words = socket->readLine(8192).split(' ');
        const QUrl url = QUrl::fromEncoded(words.value(1));
        const QUrlQuery query(url);
        const bool ours = m_server && url.path() == QLatin1String("/callback") && query.queryItemValue(QStringLiteral("state")) == m_state;
        const QString code = query.queryItemValue(QStringLiteral("code"));
        const QByteArray text = !ours ? "Not found." : code.isEmpty() ? "Spotify did not connect. You can close this page." : "Done. You can close this page.";
        socket->write((ours ? "HTTP/1.1 200 OK" : "HTTP/1.1 404 Not Found") + QByteArray("\r\nContent-Type: text/plain\r\nConnection: close\r\nContent-Length: ")
                      + QByteArray::number(text.size()) + "\r\n\r\n" + text);
        socket->disconnectFromHost();
        // Anything else on this computer can knock here too; only the answer with our state counts.
        if (!ours)
            return;
        stopListening();
        if (code.isEmpty()) {
            setError(QStringLiteral("Spotify did not connect: %1.").arg(query.queryItemValue(QStringLiteral("error"))));
            return;
        }
        askToken({{QStringLiteral("grant_type"), QStringLiteral("authorization_code")},
                  {QStringLiteral("code"), code},
                  {QStringLiteral("redirect_uri"), m_redirect},
                  {QStringLiteral("code_verifier"), m_verifier}},
                 [this](bool ok) {
                     if (ok)
                         check();
                 });
    });
}

void SpotifyLibrary::askToken(const QList<QPair<QString, QString>> &form, std::function<void(bool)> done)
{
    QByteArray body = "client_id=" + QUrl::toPercentEncoding(m_clientId);
    for (const auto &[key, value] : form)
        body += '&' + key.toLatin1() + '=' + QUrl::toPercentEncoding(value);
    QUrl url = m_accounts;
    url.setPath(QStringLiteral("/api/token"));
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/x-www-form-urlencoded"));
    QNetworkReply *reply = m_net->post(request, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, done] {
        reply->deleteLater();
        const QJsonObject json = QJsonDocument::fromJson(reply->readAll()).object();
        const QString token = json.value(QStringLiteral("access_token")).toString();
        if (!token.isEmpty()) {
            const bool was = connected();
            m_accessToken = token;
            // A minute early, so a request never leaves with a token about to run out.
            m_expires = QDateTime::currentDateTimeUtc().addSecs(json.value(QStringLiteral("expires_in")).toInt(3600) - 60);
            const QString refresh = json.value(QStringLiteral("refresh_token")).toString();
            if (!refresh.isEmpty()) {
                m_refreshToken = refresh;
                save();
            }
            setError(QString());
            if (!was && connected())
                Q_EMIT connectedChanged();
            done(true);
            return;
        }
        const QString why = json.value(QStringLiteral("error")).toString();
        if (why == QLatin1String("invalid_grant")) {
            // Spotify ends a sign-in after six months, or when the app is removed from the account.
            signOut();
            setError(QStringLiteral("The Spotify sign-in has ended. Connect again."));
        } else {
            setError(why == QLatin1String("invalid_client") ? QStringLiteral("Spotify does not know this Client ID.")
                                                           : QStringLiteral("Could not reach Spotify."));
        }
        done(false);
    });
}

void SpotifyLibrary::signOut()
{
    ++m_generation;
    m_accessToken.clear();
    m_refreshToken.clear();
    m_liked = false;
    save();
    setError(QString());
    Q_EMIT connectedChanged();
    Q_EMIT changed();
}

void SpotifyLibrary::call(const QByteArray &verb, const QString &path, const QString &uri, Done done, bool retried)
{
    if (m_accessToken.isEmpty() || QDateTime::currentDateTimeUtc() >= m_expires) {
        askToken({{QStringLiteral("grant_type"), QStringLiteral("refresh_token")}, {QStringLiteral("refresh_token"), m_refreshToken}},
                 [=, this](bool ok) {
                     if (ok)
                         call(verb, path, uri, done, true);
                     else
                         done(0, QByteArray());
                 });
        return;
    }
    QUrl url = m_api;
    url.setPath(path);
    url.setQuery(QStringLiteral("uris=") + QString::fromLatin1(QUrl::toPercentEncoding(uri)));
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", "Bearer " + m_accessToken.toLatin1());
    QNetworkReply *reply = m_net->sendCustomRequest(request, verb);
    connect(reply, &QNetworkReply::finished, this, [=, this] {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 401 && !retried) {
            m_accessToken.clear();
            call(verb, path, uri, done, true);
            return;
        }
        if (status != 200)
            setError(explain(status));
        else
            setError(QString());
        done(status, reply->readAll());
    });
}

QString SpotifyLibrary::explain(int status) const
{
    switch (status) {
    case 401:
        return QStringLiteral("Spotify did not accept the sign-in. Disconnect and connect again.");
    case 403:
        return QStringLiteral("Spotify refused. The app's owner needs Premium, and the account must be the owner's or added in the app's User Management.");
    case 429:
        return QStringLiteral("Too many requests to Spotify. Try again later.");
    default:
        return QStringLiteral("Could not reach Spotify.");
    }
}

void SpotifyLibrary::setTrack(const QString &uri)
{
    if (uri == m_uri)
        return;
    m_uri = uri;
    m_liked = false;
    ++m_generation;
    Q_EMIT changed();
    check();
}

void SpotifyLibrary::check()
{
    if (!connected() || m_clientId.isEmpty() || m_uri.isEmpty())
        return;
    const int asked = ++m_generation;
    call("GET", QStringLiteral("/v1/me/library/contains"), m_uri, [this, asked](int status, const QByteArray &body) {
        if (status != 200 || asked != m_generation)
            return;
        m_liked = QJsonDocument::fromJson(body).array().at(0).toBool();
        Q_EMIT changed();
    });
}

void SpotifyLibrary::toggle()
{
    if (!connected() || m_uri.isEmpty())
        return;
    const bool want = !m_liked;
    const int asked = ++m_generation;
    // Shown at once, and taken back if Spotify says no.
    m_liked = want;
    Q_EMIT changed();
    call(want ? "PUT" : "DELETE", QStringLiteral("/v1/me/library"), m_uri, [this, asked, want](int status, const QByteArray &) {
        if (status == 200 || asked != m_generation)
            return;
        m_liked = !want;
        Q_EMIT changed();
    });
}

void SpotifyLibrary::readTrack()
{
    QDBusMessage get = QDBusMessage::createMethodCall(kService, kPath, kProperties, QStringLiteral("Get"));
    get << kPlayer << QStringLiteral("Metadata");
    // Never starts Spotify, only asks it if it runs.
    get.setAutoStartService(false);
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(get), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<QDBusVariant> reply = *w;
        if (reply.isValid())
            setTrack(trackIn(reply.value().variant()));
    });
}

void SpotifyLibrary::onPlayerChanged(const QString &iface, const QVariantMap &values, const QStringList &)
{
    if (iface == kPlayer && values.contains(QStringLiteral("Metadata")))
        setTrack(trackIn(values.value(QStringLiteral("Metadata"))));
}
