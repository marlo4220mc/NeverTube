#include "comment_list.h"

#include <cstdio>

#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QVBoxLayout>

#include "../i18n.h"
#include "icons.h"
#include "theme.h"
#include "thumbnail_cache.h"

namespace {

// Fallback avatar: the user glyph inside the 36 px box (same size as a real
// avatar) so the row does not reflow when the image arrives.
QPixmap avatarPlaceholder(int size)
{
    return nt::icon(nt::Icon::User, nt::kMuted, size).pixmap(size, size);
}

// Text of the "Ver respuestas" control for a comment. The server sends the
// count as localized text ("755", "1,2 mil"); it is shown verbatim.
QString repliesText(const CommentInfo &comment)
{
    const QString count = !comment.replyCountText.isEmpty()
        ? comment.replyCountText
        : QString::number(comment.replyCount);
    return nt::tr("comments.replies").arg(count);
}

} // namespace

CommentList::CommentList(ThumbnailCache *thumbs, QWidget *parent)
    : QFrame(parent)
    , m_thumbs(thumbs)
{
    setObjectName(QStringLiteral("commentsCard"));
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 12, 10);
    root->setSpacing(8);

    // Header: title, total count and the sort control.
    m_headerRow = new QWidget(this);
    auto *head = new QHBoxLayout(m_headerRow);
    head->setContentsMargins(0, 0, 0, 0);
    head->setSpacing(8);
    m_title = new QLabel(m_headerRow);
    m_title->setObjectName(QStringLiteral("commentsTitle"));
    nt::bindText(m_title, "comments.title");
    head->addWidget(m_title);
    m_count = new QLabel(m_headerRow);
    m_count->setObjectName(QStringLiteral("commentsCount"));
    m_count->hide();
    head->addWidget(m_count);
    head->addStretch(1);
    m_sortBtn = new QPushButton(m_headerRow);
    m_sortBtn->setObjectName(QStringLiteral("commentsSort"));
    m_sortBtn->setCursor(Qt::PointingHandCursor);
    m_sortBtn->hide();
    head->addWidget(m_sortBtn);
    root->addWidget(m_headerRow);

    m_sortMenu = new QMenu(this);
    m_sortBtn->setMenu(m_sortMenu);

    // Collapsed state: a single button asks for the first page.
    m_expandBtn = new QPushButton(this);
    m_expandBtn->setObjectName(QStringLiteral("commentsExpand"));
    m_expandBtn->setCursor(Qt::PointingHandCursor);
    nt::bindText(m_expandBtn, "comments.show");
    connect(m_expandBtn, &QPushButton::clicked, this,
            &CommentList::onExpandClicked);
    root->addWidget(m_expandBtn);

    // Status line (loading / notice / error) and its retry.
    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("commentsStatus"));
    m_status->setWordWrap(true);
    m_status->hide();
    root->addWidget(m_status);
    m_retryBtn = new QPushButton(this);
    m_retryBtn->setObjectName(QStringLiteral("commentsRetry"));
    m_retryBtn->setCursor(Qt::PointingHandCursor);
    nt::bindText(m_retryBtn, "comments.retry");
    m_retryBtn->hide();
    connect(m_retryBtn, &QPushButton::clicked, this,
            &CommentList::onRetryClicked);
    root->addWidget(m_retryBtn);

    // The list and its "Mostrar más".
    m_listHost = new QWidget(this);
    m_listLay = new QVBoxLayout(m_listHost);
    m_listLay->setContentsMargins(0, 0, 0, 0);
    m_listLay->setSpacing(14);
    m_listHost->hide();
    root->addWidget(m_listHost);

    m_moreBtn = new QPushButton(this);
    m_moreBtn->setObjectName(QStringLiteral("commentsMore"));
    m_moreBtn->setCursor(Qt::PointingHandCursor);
    nt::bindText(m_moreBtn, "comments.more");
    m_moreBtn->hide();
    connect(m_moreBtn, &QPushButton::clicked, this, [this]() {
        if (m_moreToken.isEmpty())
            return;
        m_moreBtn->setEnabled(false);
        emit pageRequested(m_videoId, m_moreToken, false);
    });
    root->addWidget(m_moreBtn);

    if (m_thumbs) {
        connect(m_thumbs, &ThumbnailCache::ready, this,
                &CommentList::onAvatarReady);
    }
    showCollapsed();
    // No video yet: the card stays out of the way until setVideoId() says
    // which video it belongs to.
    setVisible(false);
}

void CommentList::setVideoId(const QString &videoId)
{
    m_videoId = videoId;
    // With no video (empty player) the card is not there at all; it appears
    // with the first video and collapses again on every change.
    setVisible(!videoId.isEmpty());
    clearRows();
    m_sorts.clear();
    m_moreToken.clear();
    m_sortMenu->clear();
    m_count->clear();
    m_count->hide();
    m_sortBtn->hide();
    m_expanded = false;
    m_loading = false;
    showCollapsed();
}

void CommentList::showCollapsed()
{
    m_headerRow->show();
    m_expandBtn->show();
    m_expandBtn->setEnabled(true);
    m_status->hide();
    m_retryBtn->hide();
    m_listHost->hide();
    m_moreBtn->hide();
}

void CommentList::showLoading()
{
    m_loading = true;
    m_status->setText(nt::tr("comments.loading"));
    m_status->show();
    m_retryBtn->hide();
    m_expandBtn->hide();
    m_listHost->hide();
    m_moreBtn->hide();
}

void CommentList::onExpandClicked()
{
    if (m_expanded || m_videoId.isEmpty())
        return;
    m_expanded = true;
    showLoading();
    emit loadRequested(m_videoId);
}

void CommentList::onRetryClicked()
{
    if (m_videoId.isEmpty())
        return;
    if (m_expanded) {
        showLoading();
        emit loadRequested(m_videoId);
    } else {
        onExpandClicked();
    }
}

void CommentList::clearRows()
{
    while (QLayoutItem *item = m_listLay->takeAt(0)) {
        if (QWidget *w = item->widget())
            w->deleteLater();
        delete item;
    }
    m_rows.clear();
    m_avatarWaiters.clear();
}

void CommentList::setFirstPage(const CommentPage &page)
{
    m_loading = false;
    if (!page.available) {
        setNotice(!page.notice.isEmpty() ? page.notice
                                         : nt::tr("comments.disabled"));
        return;
    }
    m_expanded = true;
    m_expandBtn->hide();
    m_retryBtn->hide();
    m_status->hide();

    m_count->setText(page.totalText);
    m_count->setVisible(!page.totalText.isEmpty());

    // Sort menu: rebuilt from the page (the selected one is checked). An empty
    // menu hides the control instead of showing a dead button.
    m_sortMenu->clear();
    m_sorts = page.sorts;
    QString selectedTitle;
    for (const CommentSort &sort : page.sorts) {
        QAction *action = m_sortMenu->addAction(sort.title);
        action->setCheckable(true);
        action->setChecked(sort.selected);
        if (sort.selected)
            selectedTitle = sort.title;
        const QString token = sort.token;
        connect(action, &QAction::triggered, this, [this, token]() {
            showLoading();
            emit pageRequested(m_videoId, token, true);
        });
    }
    if (!page.sorts.isEmpty()) {
        m_sortBtn->setText(selectedTitle.isEmpty()
                               ? nt::tr("comments.sort")
                               : selectedTitle);
        m_sortBtn->show();
    } else {
        m_sortBtn->hide();
    }

    clearRows();
    for (const CommentInfo &comment : page.comments)
        m_listLay->addWidget(buildRow(comment, false));

    m_moreToken = page.continuation;
    m_moreBtn->setEnabled(true);
    m_moreBtn->setVisible(!m_moreToken.isEmpty());
    m_listHost->show();

    if (page.comments.isEmpty() && m_moreToken.isEmpty()) {
        m_status->setText(nt::tr("comments.empty"));
        m_status->show();
    }
}

void CommentList::applyBatch(const CommentBatch &batch)
{
    m_loading = false;
    m_expandBtn->hide();
    m_retryBtn->hide();
    m_status->hide();
    if (batch.replace)
        clearRows();
    for (const CommentInfo &comment : batch.comments)
        m_listLay->addWidget(buildRow(comment, false));
    m_moreToken = batch.continuation;
    m_moreBtn->setEnabled(true);
    m_moreBtn->setVisible(!m_moreToken.isEmpty());
    m_listHost->show();
}

void CommentList::applyReplies(const QString &parentCommentId,
                               const CommentBatch &batch)
{
    const auto it = m_rows.find(parentCommentId);
    if (it == m_rows.end())
        return;
    Row &row = it.value();
    for (const CommentInfo &comment : batch.comments) {
        if (row.repliesLay)
            row.repliesLay->addWidget(buildRow(comment, true));
    }
    row.token = batch.continuation;
    row.loaded = true;
    if (row.repliesBtn) {
        if (row.token.isEmpty()) {
            row.repliesBtn->hide();
        } else {
            row.repliesBtn->setText(nt::tr("comments.moreReplies"));
            row.repliesBtn->setEnabled(true);
            row.repliesBtn->show();
        }
    }
}

void CommentList::setFailed()
{
    m_loading = false;
    m_expandBtn->hide();
    m_moreBtn->hide();
    m_status->setText(nt::tr("comments.failed"));
    m_status->show();
    m_retryBtn->show();
}

void CommentList::setNotice(const QString &text)
{
    m_loading = false;
    m_expanded = false;
    m_expandBtn->hide();
    m_moreBtn->hide();
    m_listHost->hide();
    m_retryBtn->hide();
    m_count->hide();
    m_sortBtn->hide();
    m_status->setText(text);
    m_status->show();
}

QWidget *CommentList::buildRow(const CommentInfo &comment, bool isReply)
{
    auto *row = new QWidget(m_listHost);
    row->setObjectName(QStringLiteral("commentRow"));
    auto *h = new QHBoxLayout(row);
    // Replies are indented so they read as answers of the comment above.
    h->setContentsMargins(isReply ? 44 : 0, 0, 0, 0);
    h->setSpacing(10);

    // Avatar: circular crop of the channel image (or the user glyph while it
    // loads / when there is none).
    auto *avatar = new QLabel(row);
    avatar->setObjectName(QStringLiteral("commentAvatar"));
    avatar->setFixedSize(36, 36);
    const QString key = comment.authorAvatarUrl;
    QPixmap pm = key.isEmpty() ? QPixmap() : m_thumbs ? m_thumbs->pixmap(key)
                                                      : QPixmap();
    if (!pm.isNull()) {
        avatar->setPixmap(nt::circularAvatar(pm, 36));
    } else {
        avatar->setPixmap(avatarPlaceholder(36));
        if (!key.isEmpty() && m_thumbs) {
            m_avatarWaiters[key].append(avatar);
            m_thumbs->request(key, key);
        }
    }
    h->addWidget(avatar, 0, Qt::AlignTop);

    auto *body = new QVBoxLayout;
    body->setContentsMargins(0, 0, 0, 0);
    body->setSpacing(4);

    // Author · date (+ creator badge).
    auto *head = new QHBoxLayout;
    head->setContentsMargins(0, 0, 0, 0);
    head->setSpacing(6);
    auto *author = new QLabel(row);
    author->setObjectName(QStringLiteral("commentAuthor"));
    author->setTextFormat(Qt::PlainText);
    author->setText(comment.author);
    head->addWidget(author);
    if (comment.isCreator) {
        auto *badge = new QLabel(nt::tr("comments.creator"), row);
        badge->setObjectName(QStringLiteral("commentCreator"));
        head->addWidget(badge);
    }
    if (!comment.publishedTime.isEmpty()) {
        auto *time = new QLabel(comment.publishedTime, row);
        time->setObjectName(QStringLiteral("commentTime"));
        time->setTextFormat(Qt::PlainText);
        head->addWidget(time);
    }
    head->addStretch(1);
    body->addLayout(head);

    // Comment text: PLAIN text (the payload gives no runs) so an accidental
    // "<b>" is shown literally and can never be interpreted as markup.
    auto *text = new QLabel(row);
    text->setObjectName(QStringLiteral("commentText"));
    text->setTextFormat(Qt::PlainText);
    text->setWordWrap(true);
    text->setTextInteractionFlags(Qt::TextSelectableByMouse);
    text->setText(comment.text);
    body->addWidget(text);

    // Toolbar: likes and "Ver respuestas".
    if (!comment.likeCount.isEmpty() || !isReply) {
        auto *tools = new QHBoxLayout;
        tools->setContentsMargins(0, 0, 0, 0);
        tools->setSpacing(10);
        if (!comment.likeCount.isEmpty()) {
            auto *likeIcon = new QLabel(row);
            likeIcon->setObjectName(QStringLiteral("commentLikeIcon"));
            likeIcon->setPixmap(nt::icon(nt::Icon::Thumb, nt::kMuted, 14)
                                    .pixmap(14, 14));
            likeIcon->setFixedSize(14, 14);
            tools->addWidget(likeIcon);
            auto *likes = new QLabel(comment.likeCount, row);
            likes->setObjectName(QStringLiteral("commentLikes"));
            likes->setTextFormat(Qt::PlainText);
            tools->addWidget(likes);
        }

        // Replies box (top-level comments only) and their button.
        QVBoxLayout *repliesLay = nullptr;
        QPushButton *repliesBtn = nullptr;
        if (!isReply && !comment.repliesContinuation.isEmpty()) {
            repliesBtn = new QPushButton(repliesText(comment), row);
            repliesBtn->setObjectName(QStringLiteral("commentReplies"));
            repliesBtn->setCursor(Qt::PointingHandCursor);
            repliesBtn->setFlat(true);
            const QString commentId = comment.id;
            connect(repliesBtn, &QPushButton::clicked, this,
                    [this, commentId]() {
                        const auto it = m_rows.find(commentId);
                        if (it == m_rows.end() || it.value().token.isEmpty())
                            return;
                        it.value().repliesBtn->setEnabled(false);
                        emit repliesRequested(m_videoId, commentId,
                                              it.value().token);
                    });
            tools->addWidget(repliesBtn);
        }
        tools->addStretch(1);
        body->addLayout(tools);

        if (!isReply) {
            repliesLay = new QVBoxLayout;
            repliesLay->setContentsMargins(0, 4, 0, 0);
            repliesLay->setSpacing(10);
            body->addLayout(repliesLay);
            if (repliesBtn) {
                Row entry;
                entry.repliesLay = repliesLay;
                entry.repliesBtn = repliesBtn;
                entry.token = comment.repliesContinuation;
                m_rows.insert(comment.id, entry);
            }
        }
    }

    h->addLayout(body, 1);
    return row;
}

void CommentList::onAvatarReady(const QString &key)
{
    const auto it = m_avatarWaiters.find(key);
    if (it == m_avatarWaiters.end() || !m_thumbs)
        return;
    const QPixmap pm = m_thumbs->pixmap(key);
    if (pm.isNull())
        return;
    const QPixmap circular = nt::circularAvatar(pm, 36);
    for (QLabel *label : it.value()) {
        if (label)
            label->setPixmap(circular);
    }
    m_avatarWaiters.erase(it);
}

bool CommentList::selfTest()
{
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::printf("  COMMENTS-UI %s: %s\n", cond ? "OK" : "FAIL", what);
        ok = ok && cond;
    };

    ThumbnailCache thumbs(QStringLiteral("comments-selftest"), 1 << 20);
    CommentList list(&thumbs);

    // Collapsed: the card only offers "Ver comentarios"; nothing is fetched.
    list.setVideoId(QStringLiteral("vid123"));
    check(!list.m_expandBtn->isHidden(),
          "estado inicial colapsado con el boton de ver");
    check(list.m_listHost->isHidden(), "lista oculta antes de cargar");

    // First page: total, sort menu, rows and the "Mostrar mas".
    CommentPage page;
    page.available = true;
    page.totalText = QStringLiteral("2,4 M");
    page.continuation = QStringLiteral("MORE");
    CommentSort s1;
    s1.title = QStringLiteral("Destacados");
    s1.token = QStringLiteral("T1");
    s1.selected = true;
    CommentSort s2;
    s2.title = QStringLiteral("Más recientes");
    s2.token = QStringLiteral("T2");
    page.sorts = {s1, s2};
    CommentInfo c1;
    c1.id = QStringLiteral("C1");
    c1.author = QStringLiteral("@a");
    c1.text = QStringLiteral("hola");
    c1.likeCount = QStringLiteral("12");
    c1.replyCountText = QStringLiteral("755");
    c1.replyCount = 755;
    c1.repliesContinuation = QStringLiteral("R1");
    CommentInfo c2;
    c2.id = QStringLiteral("C2");
    c2.author = QStringLiteral("@b");
    c2.text = QStringLiteral("adios");
    page.comments = {c1, c2};
    list.setFirstPage(page);
    check(!list.m_listHost->isHidden(), "lista visible tras la primera pagina");
    check(!list.m_sortBtn->isHidden(), "el boton de orden aparece con el menu");
    check(list.m_expandBtn->isHidden(),
          "el boton de ver se oculta al cargar");
    check(list.m_rows.size() == 1 && list.m_rows.value(QStringLiteral("C1")).token
              == QLatin1String("R1"),
          "el comentario con respuestas queda registrado");
    check(!list.m_moreBtn->isHidden(), "mostrar mas visible con token");

    // A sort change REPLACES the list and, without token, hides "Mostrar mas".
    CommentBatch rep;
    rep.replace = true;
    CommentInfo c3;
    c3.id = QStringLiteral("C3");
    c3.author = QStringLiteral("@c");
    c3.text = QStringLiteral("nuevo");
    rep.comments = {c3};
    list.applyBatch(rep);
    check(list.m_rows.isEmpty(), "el cambio de orden limpia las filas");
    check(list.m_moreBtn->isHidden(), "sin token se oculta mostrar mas");

    // Replies appended under their parent; the button disappears when the
    // thread is complete.
    list.setFirstPage(page);
    CommentBatch rb;
    CommentInfo r1;
    r1.id = QStringLiteral("R1");
    r1.author = QStringLiteral("@a");
    r1.text = QStringLiteral("respuesta");
    r1.replyLevel = 1;
    rb.comments = {r1};
    list.applyReplies(QStringLiteral("C1"), rb);
    check(list.m_rows.value(QStringLiteral("C1")).loaded,
          "las respuestas se aplican a su comentario");
    check(list.m_rows.value(QStringLiteral("C1")).repliesBtn->isHidden(),
          "sin mas respuestas el boton desaparece");

    // A notice (comments disabled / empty) leaves the card without a list.
    list.setNotice(QStringLiteral("Los comentarios estan desactivados"));
    check(list.m_listHost->isHidden(), "el aviso oculta la lista");
    check(list.m_expandBtn->isHidden(), "el aviso oculta el boton de ver");

    std::printf("COMMENTS-UI SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}