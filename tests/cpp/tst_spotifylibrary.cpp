#include "spotifylibrary.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QFile>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QUrlQuery>

// Stands in for Spotify: answers each request from a list and keeps what was asked.
class FakeSpotify : public QTcpServer
{
public:
    QStringList asked;
    QList<QPair<int, QByteArray>> answers;
    FakeSpotify()
    {
        listen(QHostAddress::LocalHost);
        connect(this, &QTcpServer::newConnection, this, [this] {
            QTcpSocket *s = nextPendingConnection();
            connect(s, &QTcpSocket::readyRead, this, [this, s] {
                const QByteArray all = s->property("got").toByteArray() + s->readAll();
                s->setProperty("got", all);
                const qsizetype head = all.indexOf("\r\n\r\n");
                if (head < 0)
                    return;
                const qsizetype at = all.toLower().indexOf("content-length: ");
                const qsizetype length = at < 0 || at > head ? 0 : all.mid(at + 16, all.indexOf('\r', at) - at - 16).toInt();
                if (all.size() < head + 4 + length)
                    return;
                asked << QString::fromLatin1(all.left(all.indexOf(" HTTP"))) + QLatin1Char(' ') + QString::fromLatin1(all.mid(head + 4));
                const auto answer = answers.isEmpty() ? qMakePair(500, QByteArray()) : answers.takeFirst();
                s->write("HTTP/1.1 " + QByteArray::number(answer.first) + " X\r\nConnection: close\r\nContent-Length: " + QByteArray::number(answer.second.size())
                         + "\r\n\r\n" + answer.second);
                s->disconnectFromHost();
            });
        });
    }
    QUrl url() const { return QUrl(QStringLiteral("http://127.0.0.1:%1").arg(serverPort())); }
};

// Spotify's side of the session bus, as far as the current song goes.
class FakePlayer : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2.Player")
    Q_PROPERTY(QVariantMap Metadata READ metadata)
public:
    QVariant id;
    QVariantMap metadata() const { return {{QStringLiteral("mpris:trackid"), id}}; }
    void announce()
    {
        QDBusMessage m = QDBusMessage::createSignal(QStringLiteral("/org/mpris/MediaPlayer2"), QStringLiteral("org.freedesktop.DBus.Properties"),
                                                    QStringLiteral("PropertiesChanged"));
        m << QStringLiteral("org.mpris.MediaPlayer2.Player") << QVariantMap{{QStringLiteral("Metadata"), metadata()}} << QStringList();
        QDBusConnection(QStringLiteral("player")).send(m);
    }
};

class TestSpotifyLibrary : public QObject
{
    Q_OBJECT
    const QByteArray token = R"({"access_token":"a1","expires_in":3600,"refresh_token":"r2"})";
    const QString song = QStringLiteral("spotify:track:7a3LWj5xSFhFRYmztS8wgK");

    static void signedIn(const QString &file)
    {
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(R"({"refresh_token":"r1"})");
    }

private Q_SLOTS:
    void trackUris()
    {
        QCOMPARE(SpotifyLibrary::trackUri(QStringLiteral("/com/spotify/track/7a3LWj5xSFhFRYmztS8wgK")), song);
        QCOMPARE(SpotifyLibrary::trackUri(QStringLiteral("spotify:track:7a3LWj5xSFhFRYmztS8wgK")), song);
        QCOMPARE(SpotifyLibrary::trackUri(QStringLiteral("/com/spotify/ad/123")), QString());
        QCOMPARE(SpotifyLibrary::trackUri(QStringLiteral("/org/mpris/MediaPlayer2/firefox")), QString());
    }

    void followsTheSongOnTheBus()
    {
        // No saved sign-in is read, so nothing goes to the real Spotify.
        QStandardPaths::setTestModeEnabled(true);
        QDBusConnection bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("player"));
        FakePlayer player;
        player.id = QStringLiteral("/com/spotify/track/7a3LWj5xSFhFRYmztS8wgK");
        QVERIFY(bus.registerObject(QStringLiteral("/org/mpris/MediaPlayer2"), &player, QDBusConnection::ExportAllProperties));
        if (!bus.registerService(QStringLiteral("org.mpris.MediaPlayer2.spotify")))
            QSKIP("Spotify itself is on this bus");
        SpotifyLibrary s;
        QTRY_VERIFY(s.canLike());
        player.id = QStringLiteral("/com/spotify/ad/1");
        player.announce();
        QTRY_VERIFY(!s.canLike());
        player.id = QVariant::fromValue(QDBusObjectPath(QStringLiteral("/com/spotify/track/abc")));
        player.announce();
        QTRY_VERIFY(s.canLike());
    }

    void sendsNothingBeforeSignIn()
    {
        QTemporaryDir dir;
        FakeSpotify web;
        SpotifyLibrary s(dir.filePath(QStringLiteral("t.json")), web.url(), web.url());
        s.setClientId(QStringLiteral("id"));
        s.setTrack(song);
        s.toggle();
        QTest::qWait(100);
        QVERIFY(s.canLike() && !s.connected() && !s.liked());
        QVERIFY(web.asked.isEmpty());
    }

    void signsInThroughTheBrowser()
    {
        QTemporaryDir dir;
        FakeSpotify web;
        const QString file = dir.filePath(QStringLiteral("t.json"));
        SpotifyLibrary s(file, web.url(), web.url());
        QVERIFY(s.beginSignIn().isEmpty());
        QVERIFY(!s.error().isEmpty());
        s.setClientId(QStringLiteral("id"));
        const QUrlQuery query(s.beginSignIn());
        QCOMPARE(query.queryItemValue(QStringLiteral("code_challenge_method")), QStringLiteral("S256"));
        const QUrl back(query.queryItemValue(QStringLiteral("redirect_uri"), QUrl::FullyDecoded));
        QCOMPARE(back.path(), QStringLiteral("/callback"));
        const auto visit = [&](const QString &state) {
            QTcpSocket browser;
            browser.connectToHost(QHostAddress::LocalHost, quint16(back.port()));
            browser.write("GET /callback?code=c1&state=" + state.toLatin1() + " HTTP/1.1\r\n\r\n");
            QTRY_VERIFY(browser.state() == QAbstractSocket::UnconnectedState);
        };
        // Someone else's answer is ignored and the wait goes on.
        visit(QStringLiteral("wrong"));
        QVERIFY(s.connecting() && web.asked.isEmpty());
        web.answers = {{200, token}};
        visit(query.queryItemValue(QStringLiteral("state")));
        QTRY_VERIFY(s.connected());
        QVERIFY(!s.connecting());
        QVERIFY(web.asked.first().contains(QLatin1String("code=c1")) && web.asked.first().contains(QLatin1String("code_verifier=")));
        // The sign-in is kept, for this user only.
        QCOMPARE(QFile::permissions(file) & (QFileDevice::ReadGroup | QFileDevice::ReadOther), QFileDevice::Permissions());
        QVERIFY(SpotifyLibrary(file, web.url(), web.url()).connected());
        s.signOut();
        QVERIFY(!QFile::exists(file));
    }

    void checksAndToggles()
    {
        QTemporaryDir dir;
        FakeSpotify web;
        const QString file = dir.filePath(QStringLiteral("t.json"));
        signedIn(file);
        SpotifyLibrary s(file, web.url(), web.url());
        s.setClientId(QStringLiteral("id"));
        web.answers = {{200, token}, {200, "[true]"}, {200, ""}, {403, ""}};
        s.setTrack(song);
        QTRY_VERIFY(s.liked());
        QVERIFY(web.asked.at(0).contains(QLatin1String("refresh_token=r1")));
        QVERIFY(web.asked.at(1).startsWith(QLatin1String("GET /v1/me/library/contains?uris=spotify%3Atrack%3A7a3LWj5xSFhFRYmztS8wgK")));
        s.toggle();
        QVERIFY(!s.liked());
        QTRY_COMPARE(web.asked.size(), 3);
        QVERIFY(web.asked.at(2).startsWith(QLatin1String("DELETE /v1/me/library?uris=")));
        // Refused: the heart goes back, and the settings page can say why.
        s.toggle();
        QVERIFY(s.liked());
        QTRY_VERIFY(!s.liked());
        QVERIFY(web.asked.at(3).startsWith(QLatin1String("PUT ")));
        QVERIFY(s.error().contains(QLatin1String("Premium")));
    }

    void anEndedSignInIsForgotten()
    {
        QTemporaryDir dir;
        FakeSpotify web;
        const QString file = dir.filePath(QStringLiteral("t.json"));
        signedIn(file);
        SpotifyLibrary s(file, web.url(), web.url());
        web.answers = {{400, R"({"error":"invalid_grant"})"}};
        s.setClientId(QStringLiteral("id"));
        s.setTrack(song);
        QTRY_VERIFY(!s.connected());
        QVERIFY(!s.error().isEmpty() && !QFile::exists(file));
    }

    void offlineKeepsTheSignIn()
    {
        QTemporaryDir dir;
        FakeSpotify web;
        const QString file = dir.filePath(QStringLiteral("t.json"));
        signedIn(file);
        SpotifyLibrary s(file, web.url(), web.url());
        s.setClientId(QStringLiteral("id"));
        web.answers = {{503, ""}};
        s.setTrack(song);
        QTRY_VERIFY(!s.error().isEmpty());
        QVERIFY(s.connected() && QFile::exists(file));
    }
};

QTEST_GUILESS_MAIN(TestSpotifyLibrary)
#include "tst_spotifylibrary.moc"
