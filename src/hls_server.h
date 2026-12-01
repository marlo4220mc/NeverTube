#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>

class QTcpServer;

namespace sabr {
class SabrSession;
}

class HlsServer : public QObject
{
    Q_OBJECT

public:
    explicit HlsServer(QObject *parent = nullptr);
    ~HlsServer() override;

    QString start();
    bool isRunning() const { return m_server != nullptr; }
    QString origin() const { return m_origin; }
    static QString masterDirPath();

    void registerSabrSession(const QString &sessionId,
                             sabr::SabrSession *session);
    void unregisterSabrSession(const QString &sessionId);

private:
    void onNewConnection();

    QTcpServer *m_server = nullptr;
    QString m_origin;
    QHash<QString, QPointer<sabr::SabrSession>> m_sabrSessions;
};
