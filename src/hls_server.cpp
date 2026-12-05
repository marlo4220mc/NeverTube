#include "hls_server.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QTcpServer>
#include <QTcpSocket>

#include "sabr/sabr_session.h"
#include "stall_watchdog.h"

namespace {

void sendHttpResponse(QTcpSocket *socket, const QByteArray &statusLine,
                      const QByteArray &contentType, const QByteArray &body)
{
    if (!socket)
        return;
    QByteArray headers = QByteArrayLiteral("HTTP/1.1 ") + statusLine
        + QByteArrayLiteral("\r\nContent-Type: ") + contentType
        + QByteArrayLiteral("\r\nContent-Length: ")
        + QByteArray::number(body.size())
        + QByteArrayLiteral("\r\nConnection: close\r\n\r\n");
    socket->write(headers + body);
    socket->flush();
    socket->disconnectFromHost();
}

} // namespace

HlsServer::HlsServer(QObject *parent)
    : QObject(parent)
{
}

HlsServer::~HlsServer()
{
    if (m_server) {
        m_server->close();
        m_server->deleteLater();
    }
}

QString HlsServer::masterDirPath()
{
    const QString dir = QDir::tempPath() + QStringLiteral("/nevertube/master");
    QDir().mkpath(dir);
    return dir;
}

void HlsServer::registerSabrSession(const QString &sessionId,
                                    sabr::SabrSession *session)
{
    if (sessionId.isEmpty() || !session)
        return;
    m_sabrSessions.insert(sessionId, session);
}

void HlsServer::unregisterSabrSession(const QString &sessionId)
{
    m_sabrSessions.remove(sessionId);
}

QString HlsServer::start()
{
    if (m_server)
        return m_origin;

    masterDirPath();
    auto *server = new QTcpServer(this);
    if (!server->listen(QHostAddress::LocalHost, 0)) {
        delete server;
        return QString();
    }
    m_server = server;
    m_origin = QStringLiteral("http://127.0.0.1:%1").arg(server->serverPort());
    connect(server, &QTcpServer::newConnection,
            this, &HlsServer::onNewConnection);
    return m_origin;
}

void HlsServer::onNewConnection()
{
    static QHash<QTcpSocket *, QByteArray> buffers;
    while (QTcpSocket *socket = m_server->nextPendingConnection()) {
        buffers.insert(socket, QByteArray());
        connect(socket, &QTcpSocket::readyRead, socket, [this, socket]() {
            nt::GuiPhaseScope phase("hls::request");
            auto *buf = &buffers[socket];
            buf->append(socket->readAll());
            const int end = buf->indexOf("\r\n\r\n");
            const int endLf = buf->indexOf("\n\n");
            int limit = -1;
            if (end >= 0)
                limit = end;
            else if (endLf >= 0)
                limit = endLf;
            if (limit < 0)
                return;

            const QByteArray head = buf->left(limit).trimmed();
            const QByteArray firstLine = head.left(head.indexOf('\n')).trimmed();
            const QList<QByteArray> parts = firstLine.split(' ');
            buffers.remove(socket);

            if (parts.size() >= 2 && parts[0] == QByteArray("GET")) {
                const QByteArray path = parts[1];
                if (path.startsWith("/sabr/")) {
                    const QList<QByteArray> segs = path.mid(6).split('/');
                    if (segs.size() == 2) {
                        const QString sid = QString::fromUtf8(segs[0]);
                        const QByteArray file = segs[1];
                        sabr::SabrSession *sess = m_sabrSessions.value(sid);
                        if (sess) {
                            if (file == "master.m3u8") {
                                sendHttpResponse(
                                    socket, "200 OK",
                                    "application/vnd.apple.mpegurl",
                                    sess->masterPlaylist());
                                return;
                            }
                            if (file == "video.m3u8") {
                                sendHttpResponse(
                                    socket, "200 OK",
                                    "application/vnd.apple.mpegurl",
                                    sess->videoPlaylist());
                                return;
                            }
                            if (file == "audio.m3u8") {
                                sendHttpResponse(
                                    socket, "200 OK",
                                    "application/vnd.apple.mpegurl",
                                    sess->audioPlaylist());
                                return;
                            }
                            if (file == "v_init.mp4") {
                                sendHttpResponse(socket, "200 OK", "video/mp4",
                                                 sess->videoInitSegment());
                                return;
                            }
                            if (file == "a_init.mp4") {
                                sendHttpResponse(socket, "200 OK", "audio/mp4",
                                                 sess->audioInitSegment());
                                return;
                            }
                            if ((file.startsWith("v_") || file.startsWith("a_"))
                                && file.endsWith(".m4s")) {
                                const bool isVideo = file.startsWith("v_");
                                bool ok = false;
                                const int seq =
                                    file.mid(2, file.size() - 6).toInt(&ok);
                                if (ok && seq > 0) {
                                    QPointer<QTcpSocket> sockPtr(socket);
                                    sess->requestSegment(
                                        isVideo, seq,
                                        [sockPtr, isVideo](
                                            bool segOk,
                                            const QByteArray &data) {
                                            if (!sockPtr)
                                                return;
                                            if (segOk) {
                                                sendHttpResponse(
                                                    sockPtr, "200 OK",
                                                    isVideo ? "video/mp4"
                                                            : "audio/mp4",
                                                    data);
                                            } else {
                                                sendHttpResponse(
                                                    sockPtr,
                                                    "503 Service Unavailable",
                                                    "text/plain", QByteArray());
                                            }
                                        });
                                    return;
                                }
                            }
                        }
                    }
                    sendHttpResponse(socket, "404 Not Found", "text/plain",
                                     QByteArray());
                    return;
                }

                const int slash = path.lastIndexOf('/');
                const QByteArray name = slash >= 0 ? path.mid(slash + 1) : path;
                if (name.endsWith(QByteArray(".m3u8"))) {
                    const QByteArray filePath =
                        (masterDirPath() + QLatin1Char('/')).toUtf8() + name;
                    QFile file(QString::fromUtf8(filePath));
                    if (file.exists() && file.open(QIODevice::ReadOnly)) {
                        sendHttpResponse(socket, "200 OK",
                                         "application/vnd.apple.mpegurl",
                                         file.readAll());
                        return;
                    }
                }
            }
            sendHttpResponse(socket, "404 Not Found", "text/plain",
                             QByteArray());
        });
        connect(socket, &QTcpSocket::disconnected, socket, [socket]() {
            buffers.remove(socket);
            socket->deleteLater();
        });
        connect(socket, &QTcpSocket::errorOccurred, socket, [socket]() {
            buffers.remove(socket);
            socket->deleteLater();
        });
    }
}
