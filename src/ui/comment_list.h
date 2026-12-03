#pragma once

#include <QFrame>
#include <QHash>
#include <QVector>

#include "../models.h"

class QLabel;
class QMenu;
class QPushButton;
class QVBoxLayout;
class ThumbnailCache;

// Comments card of the watch page. Anonymous read (the app never publishes
// nor likes): it only renders what the WEB /next returns.
//
// The card loads LAZILY: fetching comments for every video would be a request
// per video the user opens without ever reading them, so the first page is
// asked for only when the person presses "Ver comentarios". Once loaded, the
// card keeps the list, the sort menu and the "Mostrar más" / "Ver respuestas"
// continuations. Changing video collapses it again.
class CommentList : public QFrame
{
    Q_OBJECT

public:
    explicit CommentList(ThumbnailCache *thumbs, QWidget *parent = nullptr);

    // New video: collapses the card and drops every row (no fetch yet).
    void setVideoId(const QString &videoId);
    // First page of fetchComments(): total, sort menu and rows.
    void setFirstPage(const CommentPage &page);
    // A later page (append) or a sort change (replace).
    void applyBatch(const CommentBatch &batch);
    // Replies of one comment, appended under it.
    void applyReplies(const QString &parentCommentId, const CommentBatch &batch);
    // The comments could not be read: the card offers a retry.
    void setFailed();
    // Comments disabled / no comments: the card shows the notice alone.
    void setNotice(const QString &text);

    // Video whose comments the card is showing (empty while none). The Watch
    // page filters late responses with it so a replaced video's answer is
    // never painted.
    QString videoId() const { return m_videoId; }

    // OFFLINE self-test (no network): the state machine of the card
    // (collapsed -> first page -> append -> sort replace -> replies -> notice).
    // Called from --selftest-comments.
    static bool selfTest();

signals:
    // The person pressed "Ver comentarios".
    void loadRequested(const QString &videoId);
    // "Mostrar más" (replace=false) or a sort change (replace=true).
    void pageRequested(const QString &videoId, const QString &token,
                       bool replace);
    // "Ver respuestas" / "Mostrar más respuestas" of one comment.
    void repliesRequested(const QString &videoId, const QString &commentId,
                          const QString &token);

private slots:
    void onExpandClicked();
    void onRetryClicked();
    void onAvatarReady(const QString &key);

private:
    QWidget *buildRow(const CommentInfo &comment, bool isReply);
    void clearRows();
    void showCollapsed();
    void showLoading();

    ThumbnailCache *m_thumbs = nullptr;
    QString m_videoId;

    QLabel *m_title = nullptr;
    QLabel *m_count = nullptr;
    QWidget *m_headerRow = nullptr;
    QPushButton *m_sortBtn = nullptr;
    QMenu *m_sortMenu = nullptr;
    QPushButton *m_expandBtn = nullptr;
    QLabel *m_status = nullptr;
    QPushButton *m_retryBtn = nullptr;
    QWidget *m_listHost = nullptr;
    QVBoxLayout *m_listLay = nullptr;
    QPushButton *m_moreBtn = nullptr;

    QVector<CommentSort> m_sorts;
    QString m_moreToken;
    bool m_expanded = false;
    bool m_loading = false;

    // Replies bookkeeping per top-level comment (their own continuation and
    // the box where they are appended).
    struct Row
    {
        QVBoxLayout *repliesLay = nullptr;
        QPushButton *repliesBtn = nullptr;
        QString token;
        bool loaded = false;
    };
    QHash<QString, Row> m_rows;
    // Avatar labels still waiting for their image.
    QHash<QString, QVector<QLabel *>> m_avatarWaiters;
};
