// SPDX-License-Identifier: GPL-2.0-or-later
#include "rexsidebarplugin.h"
#include "rexsessions.h"

#include "MainWindow.h"
#include "ViewManager.h"
#include "profile/ProfileManager.h"
#include "session/Session.h"
#include "session/SessionController.h"
#include "terminalDisplay/TerminalDisplay.h"

#include <KActionCollection>
#include <KLocalizedString>

#include <QAction>
#include <QDeadlineTimer>
#include <QDockWidget>
#include <QFile>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QApplication>
#include <QJsonArray>
#include <QKeyEvent>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QRegularExpression>
#include <QToolButton>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPointer>
#include <QTimer>
#include <QTreeView>
#include <QVBoxLayout>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

K_PLUGIN_CLASS_WITH_JSON(RexSidebarPlugin, "konsole_rexsidebar.json")

struct RexSidebarPluginPrivate {
    RexSessions sessions;
    QMap<Konsole::MainWindow *, QPointer<QDockWidget>> dock;
    QMap<Konsole::MainWindow *, QPointer<QTreeView>> tree;
    QMap<Konsole::MainWindow *, QPointer<QLabel>> status;
    QMap<Konsole::MainWindow *, QPointer<Konsole::Session>> current;
    // A switch asked for but not yet confirmed by rex-attach: the id of the row to keep
    // highlighted meanwhile, so a refresh in between doesn't flick back to the old row.
    struct Pending {
        QString id;
        QDeadlineTimer until;
    };
    QMap<Konsole::MainWindow *, Pending> pending;
    // Keys that act on Rex only while the current tab runs rex-attach; elsewhere Konsole keeps them.
    QMap<Konsole::MainWindow *, QList<QPointer<QAction>>> rexKeys;
    bool filtering = false;
};

namespace
{
// The control socket of a rex-attach that is the foreground program of a Konsole tab, or empty.
QString attachSocket(Konsole::Session *session)
{
    if (!session || !session->isRunning()) {
        return {};
    }
    const int pid = session->foregroundProcessId();
    if (pid <= 0) {
        return {};
    }
    QFile comm(QStringLiteral("/proc/%1/comm").arg(pid));
    if (!comm.open(QIODevice::ReadOnly) || comm.readAll().trimmed() != "rex-attach") {
        return {};
    }
    const QString path = QStringLiteral("%1/rex-attach/%2.sock").arg(QString::fromLocal8Bit(qgetenv("XDG_RUNTIME_DIR"))).arg(pid);
    return QFile::exists(path) ? path : QString();
}

// One request to a rex-attach control socket: a JSON line out, a JSON line back. The socket is
// local and answers at once, so a short blocking wait is fine (it times out after half a second).
QJsonObject ask(const QString &socket, const QJsonObject &request)
{
    const QByteArray path = QFile::encodeName(socket);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= int(sizeof(addr.sun_path))) {
        return {};
    }
    memcpy(addr.sun_path, path.constData(), path.size());
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return {};
    }
    timeval timeout{0, 500000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    QByteArray line;
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0) {
        const QByteArray out = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
        if (::send(fd, out.constData(), out.size(), MSG_NOSIGNAL) == out.size()) {
            char buf[4096];
            while (!line.contains('\n')) {
                const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
                if (n <= 0) {
                    break;
                }
                line.append(buf, n);
            }
        }
    }
    ::close(fd);
    return QJsonDocument::fromJson(line).object();
}

// What a rex-attach shows, if it is on this machine's server (the only one the sidebar lists).
QJsonObject shownBy(const QString &socket)
{
    if (socket.isEmpty()) {
        return {};
    }
    const QJsonObject status = ask(socket, {{QStringLiteral("status"), true}});
    return status.value(QStringLiteral("server")).toString() == QLatin1String("local") ? status : QJsonObject();
}

QModelIndex find(QAbstractItemModel *model, const QModelIndex &parent, const QString &id)
{
    for (int r = 0; r < model->rowCount(parent); ++r) {
        const QModelIndex idx = model->index(r, 0, parent);
        if (idx.data(RexSessions::IdRole).toString() == id) {
            return idx;
        }
        const QModelIndex inner = find(model, idx, id);
        if (inner.isValid()) {
            return inner;
        }
    }
    return {};
}
}

// The session of the window's current tab. Asked of Konsole each time: activeViewChanged lags when
// the tab changes while the window isn't focused.
static Konsole::Session *currentSession(Konsole::MainWindow *mainWindow)
{
    Konsole::SessionController *controller = mainWindow->viewManager()->activeViewController();
    return controller ? controller->session() : nullptr;
}

RexSidebarPlugin::RexSidebarPlugin(QObject *object, const QVariantList &args)
    : Konsole::IKonsolePlugin(object, args)
    , d(std::make_unique<RexSidebarPluginPrivate>())
{
    setName(QStringLiteral("RexSidebar"));
}

RexSidebarPlugin::~RexSidebarPlugin() = default;

void RexSidebarPlugin::createWidgetsForMainWindow(Konsole::MainWindow *mainWindow)
{
    auto *dock = new QDockWidget(mainWindow);
    dock->setWindowTitle(i18n("Rex Sessions"));
    dock->setObjectName(QStringLiteral("RexSidebarDock"));
    dock->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);
    // Only a close button: no accidental undocking from a click that drags a little.
    dock->setFeatures(QDockWidget::DockWidgetClosable);

    // Own title bar: the title, then + (new session) and close on the same row.
    auto *titleBar = new QWidget(dock);
    auto *bar = new QHBoxLayout(titleBar);
    bar->setContentsMargins(6, 2, 2, 2);
    bar->setSpacing(0);
    bar->addWidget(new QLabel(i18n("Rex Sessions"), titleBar));
    bar->addStretch();
    auto titleButton = [titleBar](const QString &icon, const QString &tip) {
        auto *button = new QToolButton(titleBar);
        button->setIcon(QIcon::fromTheme(icon));
        button->setToolTip(tip);
        button->setAutoRaise(true);
        button->setFocusPolicy(Qt::NoFocus);
        return button;
    };
    QToolButton *add = titleButton(QStringLiteral("list-add"), i18n("New Rex Session"));
    QToolButton *close = titleButton(QStringLiteral("window-close"), i18n("Hide (Ctrl+Shift+F3)"));
    bar->addWidget(add);
    bar->addWidget(close);
    dock->setTitleBarWidget(titleBar);
    connect(add, &QToolButton::clicked, this, [this, mainWindow] {
        newSession(mainWindow);
    });
    connect(close, &QToolButton::clicked, dock, &QDockWidget::hide);

    auto *body = new QWidget(dock);
    auto *layout = new QVBoxLayout(body);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto *tree = new QTreeView(body);
    tree->setModel(d->sessions.model());
    tree->setHeaderHidden(true);
    tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tree->setSelectionMode(QAbstractItemView::SingleSelection);
    tree->setUniformRowHeights(true);
    tree->setFrameShape(QFrame::NoFrame);
    tree->setIndentation(14);
    tree->setExpandsOnDoubleClick(false);
    tree->setFocusPolicy(Qt::NoFocus); // keep typing in the terminal after a click
    tree->header()->setStretchLastSection(true);
    tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(tree, &QTreeView::customContextMenuRequested, this, [this, mainWindow](const QPoint &pos) {
        contextMenu(mainWindow, pos);
    });
    layout->addWidget(tree);

    auto *status = new QLabel(body);
    status->setWordWrap(true);
    status->setContentsMargins(6, 4, 6, 4);
    status->setVisible(false);
    layout->addWidget(status);

    dock->setWidget(body);
    mainWindow->addDockWidget(Qt::LeftDockWidgetArea, dock);

    d->dock[mainWindow] = dock;
    d->tree[mainWindow] = tree;
    d->status[mainWindow] = status;

    // New sessions and split tabs open expanded, so tabs and panes show; after that, collapsing is
    // up to you (a refresh updates rows in place and never re-expands them).
    auto expandNew = [tree](const QModelIndex &parent, int first, int last) {
        for (int r = first; r <= last; ++r) {
            tree->expand(tree->model()->index(r, 0, parent));
        }
        if (parent.isValid()) {
            tree->expand(parent); // a tab that just got its second pane
        }
    };
    connect(d->sessions.model(), &QAbstractItemModel::rowsInserted, tree, expandNew);
    tree->expandAll();

    connect(tree, &QTreeView::clicked, this, [this, mainWindow](const QModelIndex &idx) {
        const QString sid = idx.data(RexSessions::SessionIdRole).toString();
        const int kind = idx.data(RexSessions::KindRole).toInt();
        if (kind == RexSessions::NewTabItem) {
            newTab(mainWindow, sid);
            return;
        }
        const QString wid = kind == RexSessions::SessionItem ? QString() : idx.data(RexSessions::WindowIdRole).toString();
        const QString bid = kind == RexSessions::PaneItem ? idx.data(RexSessions::IdRole).toString() : QString();
        show(mainWindow, sid, wid, bid);
    });
    connect(&d->sessions, &RexSessions::changed, tree, [this, mainWindow] {
        syncSelection(mainWindow);
    });
    connect(mainWindow, &QObject::destroyed, this, [this, mainWindow] {
        d->dock.remove(mainWindow);
        d->tree.remove(mainWindow);
        d->status.remove(mainWindow);
        d->current.remove(mainWindow);
        d->pending.remove(mainWindow);
        d->rexKeys.remove(mainWindow);
    });

    // Keyboard: previous/next Rex session, in sidebar order.
    auto *prev = new QAction(QIcon::fromTheme(QStringLiteral("go-up")), i18n("Previous Rex Session"), mainWindow);
    auto *next = new QAction(QIcon::fromTheme(QStringLiteral("go-down")), i18n("Next Rex Session"), mainWindow);
    mainWindow->actionCollection()->addAction(QStringLiteral("rex-sidebar-previous"), prev);
    mainWindow->actionCollection()->addAction(QStringLiteral("rex-sidebar-next"), next);
    mainWindow->actionCollection()->setDefaultShortcut(prev, QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_Up));
    mainWindow->actionCollection()->setDefaultShortcut(next, QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_Down));
    connect(prev, &QAction::triggered, this, [this, mainWindow] {
        step(mainWindow, -1);
    });
    connect(next, &QAction::triggered, this, [this, mainWindow] {
        step(mainWindow, +1);
    });

    // In a tab running rex-attach these act on Rex instead of Konsole. They never fire on their
    // own (WidgetShortcut on the main window, which never has focus): eventFilter() matches the
    // keys, so other tabs keep Konsole's meaning for them. Rebindable like any Konsole shortcut.
    auto rexKey = [this, mainWindow](const QString &name, const QString &text, const QString &icon, QList<QKeySequence> keys,
                                     std::function<void()> run) {
        auto *action = new QAction(QIcon::fromTheme(icon), text, mainWindow);
        action->setShortcutContext(Qt::WidgetShortcut);
        mainWindow->actionCollection()->addAction(name, action);
        mainWindow->actionCollection()->setDefaultShortcuts(action, keys);
        connect(action, &QAction::triggered, this, run);
        d->rexKeys[mainWindow] << action;
    };
    rexKey(QStringLiteral("rex-new-tab"), i18n("New Rex Tab (in Rex tabs)"), QStringLiteral("tab-new"), {QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_T)},
           [this, mainWindow] {
               const QString sid = shownBy(attachSocket(currentSession(mainWindow))).value(QStringLiteral("session_id")).toString();
               if (!sid.isEmpty()) {
                   newTab(mainWindow, sid);
               }
           });
    rexKey(QStringLiteral("rex-new-session"), i18n("New Rex Session (in Rex tabs)"), QStringLiteral("list-add"),
           {QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_N)}, [this, mainWindow] {
               newSession(mainWindow);
           });
    rexKey(QStringLiteral("rex-next-tab"), i18n("Next Rex Tab (in Rex tabs)"), QStringLiteral("go-next"), {QKeySequence(Qt::CTRL | Qt::Key_Tab)},
           [this, mainWindow] {
               stepTab(mainWindow, +1);
           });
    rexKey(QStringLiteral("rex-previous-tab"), i18n("Previous Rex Tab (in Rex tabs)"), QStringLiteral("go-previous"),
           {QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Tab)}, [this, mainWindow] {
               stepTab(mainWindow, -1);
           });
    if (!d->filtering) {
        qApp->installEventFilter(this);
        d->filtering = true;
    }

    syncSelection(mainWindow);
}

QList<QAction *> RexSidebarPlugin::menuBarActions(Konsole::MainWindow *mainWindow) const
{
    auto *toggle = new QAction(i18n("Show Rex Sessions"), mainWindow);
    toggle->setCheckable(true);
    mainWindow->actionCollection()->addAction(QStringLiteral("rex-sidebar-toggle"), toggle);
    mainWindow->actionCollection()->setDefaultShortcut(toggle, QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_F3));
    QDockWidget *dock = d->dock.value(mainWindow);
    if (dock) {
        toggle->setChecked(dock->isVisible());
        connect(toggle, &QAction::triggered, dock, &QDockWidget::setVisible);
        connect(dock, &QDockWidget::visibilityChanged, toggle, &QAction::setChecked);
    }
    return {toggle};
}

void RexSidebarPlugin::activeViewChanged(Konsole::SessionController *controller, Konsole::MainWindow *mainWindow)
{
    d->current[mainWindow] = controller ? controller->session() : nullptr;
    syncSelection(mainWindow);
}

void RexSidebarPlugin::syncSelection(Konsole::MainWindow *mainWindow)
{
    QTreeView *tree = d->tree.value(mainWindow);
    if (!tree) {
        return;
    }

    QLabel *status = d->status.value(mainWindow);
    const QString error = d->sessions.error();
    const bool empty = d->sessions.model()->rowCount() == 0;
    if (status) {
        status->setText(!error.isEmpty() ? error : i18n("No Rex sessions."));
        status->setVisible(!error.isEmpty() || empty);
    }

    // Highlight what the current tab's rex-attach shows: the pane of a split tab, else the tab.
    const QJsonObject shown = shownBy(attachSocket(currentSession(mainWindow)));
    QModelIndex selected;
    auto pending = d->pending.constFind(mainWindow);
    if (pending != d->pending.constEnd()) {
        const QString id = pending->id;
        const bool done = shown.value(QStringLiteral("block_id")).toString() == id || shown.value(QStringLiteral("window_id")).toString() == id
            || shown.value(QStringLiteral("session_id")).toString() == id;
        if (done || pending->until.hasExpired()) {
            d->pending.remove(mainWindow);
        } else {
            selected = find(d->sessions.model(), {}, id);
        }
    }
    if (!selected.isValid() && !shown.isEmpty()) {
        QAbstractItemModel *model = d->sessions.model();
        selected = find(model, {}, shown.value(QStringLiteral("block_id")).toString());
        if (!selected.isValid()) {
            selected = find(model, {}, shown.value(QStringLiteral("window_id")).toString());
        }
        if (!selected.isValid()) {
            selected = find(model, {}, shown.value(QStringLiteral("session_id")).toString());
        }
    }
    if (selected.isValid()) {
        if (tree->currentIndex() != selected) {
            tree->setCurrentIndex(selected);
            tree->scrollTo(selected);
        }
    } else {
        tree->clearSelection();
        tree->setCurrentIndex(QModelIndex());
    }
}

void RexSidebarPlugin::show(Konsole::MainWindow *mainWindow, const QString &sessionId, const QString &windowId, const QString &blockId)
{
    if (sessionId.isEmpty()) {
        return;
    }
    Konsole::ViewManager *views = mainWindow->viewManager();

    // The rex-attach to drive: the current tab's, or else any tab's in this window.
    Konsole::Session *viewer = nullptr;
    QString socket = attachSocket(currentSession(mainWindow));
    if (!socket.isEmpty() && !shownBy(socket).isEmpty()) {
        viewer = currentSession(mainWindow);
    } else {
        for (Konsole::Session *s : views->sessions()) {
            socket = attachSocket(s);
            if (!socket.isEmpty() && !shownBy(socket).isEmpty()) {
                viewer = s;
                break;
            }
        }
    }

    if (viewer) {
        QJsonObject target{{QStringLiteral("session_id"), sessionId}};
        if (!windowId.isEmpty()) {
            target.insert(QStringLiteral("window_id"), windowId);
        }
        if (!blockId.isEmpty()) {
            target.insert(QStringLiteral("block_id"), blockId);
        }
        ask(socket, {{QStringLiteral("switch"), target}});
        d->pending[mainWindow] = {!blockId.isEmpty() ? blockId : !windowId.isEmpty() ? windowId : sessionId, QDeadlineTimer(2000)};
        views->setCurrentSession(viewer->sessionId());
        if (!viewer->views().isEmpty()) {
            viewer->views().constFirst()->setFocus(Qt::OtherFocusReason);
        }
        // rex-attach switches asynchronously; highlight once it has.
        QTimer::singleShot(250, this, [this, mainWindow] {
            syncSelection(mainWindow);
        });
        return;
    }

    // No rex-attach yet: open a tab with one. A new rex-attach shows the session's active tab, so
    // make the chosen tab or pane active first.
    auto open = [this, mainWindow, sessionId] {
        Konsole::Session *session = mainWindow->createSession(Konsole::ProfileManager::instance()->defaultProfile(), QString());
        if (!session) {
            return;
        }
        // Set before the queued run(), as MainWindow::createSSHSession does.
        session->setProgram(RexSessions::attachPath());
        session->setArguments({QStringLiteral("rex-attach"), sessionId});
        session->setTabTitleFormat(Konsole::Session::LocalTabTitle, QStringLiteral("Rex"));
        session->setTabTitleFormat(Konsole::Session::RemoteTabTitle, QStringLiteral("Rex"));
        mainWindow->viewManager()->setCurrentSession(session->sessionId());
        QTimer::singleShot(800, this, [this, mainWindow] {
            syncSelection(mainWindow);
        });
    };
    const QString focusTarget = !blockId.isEmpty() ? blockId : windowId;
    if (focusTarget.isEmpty()) {
        open();
        return;
    }
    auto *focus = new QProcess(this);
    connect(focus, &QProcess::finished, this, [focus, open] {
        focus->deleteLater();
        open();
    });
    focus->start(RexSessions::rexPath(), {QStringLiteral("focus"), QStringLiteral("-s"), sessionId, focusTarget});
}

void RexSidebarPlugin::rex(Konsole::MainWindow *mainWindow, const QStringList &args, const std::function<void(const QJsonObject &)> &then)
{
    auto *p = new QProcess(this);
    connect(p, &QProcess::finished, this, [this, p, mainWindow, then](int code, QProcess::ExitStatus status) {
        p->deleteLater();
        if (status != QProcess::NormalExit || code != 0) {
            QString err = QString::fromUtf8(p->readAllStandardError()).trimmed();
            err.remove(QRegularExpression(QStringLiteral("^Error: ")));
            if (QLabel *label = d->status.value(mainWindow)) {
                label->setText(err.isEmpty() ? i18n("rex failed") : err);
                label->setVisible(true);
                QTimer::singleShot(6000, label, [this, mainWindow] {
                    syncSelection(mainWindow); // puts the label back to its normal state
                });
            }
            return;
        }
        d->sessions.refresh();
        if (then) {
            then(QJsonDocument::fromJson(p->readAllStandardOutput()).object());
        }
    });
    p->start(RexSessions::rexPath(), args);
}

void RexSidebarPlugin::newSession(Konsole::MainWindow *mainWindow)
{
    bool ok = false;
    const QString name = QInputDialog::getText(mainWindow, i18n("New Rex Session"), i18n("Name (leave empty for a generated one):"),
                                               QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok) {
        return;
    }
    QStringList args{QStringLiteral("session"), QStringLiteral("new"), QStringLiteral("--json")};
    // Start where the current tab is, like a new Konsole tab does.
    if (Konsole::Session *s = currentSession(mainWindow)) {
        const QString dir = s->currentWorkingDirectory();
        if (!dir.isEmpty()) {
            args << QStringLiteral("--cwd") << dir;
        }
    }
    if (!name.isEmpty()) {
        args << name;
    }
    rex(mainWindow, args, [this, mainWindow](const QJsonObject &out) {
        show(mainWindow, out.value(QStringLiteral("session_id")).toString(), {}, {});
    });
}

void RexSidebarPlugin::newTab(Konsole::MainWindow *mainWindow, const QString &sessionId)
{
    rex(mainWindow, {QStringLiteral("window"), QStringLiteral("new"), QStringLiteral("-s"), sessionId, QStringLiteral("--json")},
        [this, mainWindow, sessionId](const QJsonObject &out) {
            show(mainWindow, sessionId, out.value(QStringLiteral("window_id")).toString(), {});
        });
}

void RexSidebarPlugin::contextMenu(Konsole::MainWindow *mainWindow, const QPoint &pos)
{
    QTreeView *tree = d->tree.value(mainWindow);
    if (!tree) {
        return;
    }
    const QModelIndex idx = tree->indexAt(pos);
    const int kind = idx.data(RexSessions::KindRole).toInt();
    const QString sid = idx.data(RexSessions::SessionIdRole).toString();
    const QString wid = idx.data(RexSessions::WindowIdRole).toString();
    const QString id = idx.data(RexSessions::IdRole).toString();
    const QString name = idx.data(RexSessions::NameRole).toString();

    QMenu menu(tree);
    auto confirm = [mainWindow](const QString &title, const QString &text) {
        return QMessageBox::question(mainWindow, title, text, QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) == QMessageBox::Yes;
    };
    auto newTab = [this, mainWindow, sid] {
        this->newTab(mainWindow, sid);
    };
    // Split a tab's focused pane, or the given pane; the new pane opens in your tab.
    auto split = [this, mainWindow, sid, wid](const QString &block, const QString &direction) {
        QStringList args{QStringLiteral("split"), QStringLiteral("-s"), sid, QStringLiteral("-w"), wid, QStringLiteral("--split"), direction, QStringLiteral("--json")};
        if (!block.isEmpty()) {
            args << QStringLiteral("-b") << block;
        }
        rex(mainWindow, args, [this, mainWindow, sid, wid](const QJsonObject &out) {
            const QJsonArray blocks = out.value(QStringLiteral("block_ids")).toArray();
            show(mainWindow, sid, wid, blocks.isEmpty() ? QString() : blocks.first().toString());
        });
    };

    if (kind == RexSessions::NewTabItem) {
        return; // a click does it
    }
    if (!idx.isValid()) {
        menu.addAction(QIcon::fromTheme(QStringLiteral("list-add")), i18n("New Session…"), this, [this, mainWindow] {
            newSession(mainWindow);
        });
    } else if (kind == RexSessions::SessionItem) {
        menu.addAction(QIcon::fromTheme(QStringLiteral("tab-new")), i18n("New Tab"), this, newTab);
        menu.addAction(QIcon::fromTheme(QStringLiteral("edit-rename")), i18n("Rename Session…"), this, [this, mainWindow, sid, name] {
            bool ok = false;
            const QString label = QInputDialog::getText(mainWindow, i18n("Rename Session"), i18n("Name:"), QLineEdit::Normal, name, &ok).trimmed();
            if (ok && !label.isEmpty()) {
                rex(mainWindow, {QStringLiteral("session"), QStringLiteral("rename"), sid, label});
            }
        });
        menu.addSeparator();
        menu.addAction(QIcon::fromTheme(QStringLiteral("process-stop")), i18n("Kill Session…"), this, [this, mainWindow, sid, name, confirm] {
            if (confirm(i18n("Kill Session"), i18n("Kill the Rex session “%1”? Every program running in it ends.", name))) {
                rex(mainWindow, {QStringLiteral("kill"), sid});
            }
        });
    } else {
        if (kind == RexSessions::TabItem) {
            menu.addAction(QIcon::fromTheme(QStringLiteral("tab-new")), i18n("New Tab"), this, newTab);
        }
        const QString block = kind == RexSessions::PaneItem ? id : QString();
        menu.addAction(QIcon::fromTheme(QStringLiteral("view-split-left-right")), i18n("Split Right"), this, [split, block] {
            split(block, QStringLiteral("right"));
        });
        menu.addAction(QIcon::fromTheme(QStringLiteral("view-split-top-bottom")), i18n("Split Down"), this, [split, block] {
            split(block, QStringLiteral("below"));
        });
        if (kind == RexSessions::TabItem) {
            menu.addAction(QIcon::fromTheme(QStringLiteral("edit-rename")), i18n("Rename Tab…"), this, [this, mainWindow, sid, wid, name] {
                bool ok = false;
                const QString label = QInputDialog::getText(mainWindow, i18n("Rename Tab"), i18n("Name:"), QLineEdit::Normal, name, &ok).trimmed();
                if (ok && !label.isEmpty()) {
                    rex(mainWindow, {QStringLiteral("window"), QStringLiteral("rename"), QStringLiteral("-s"), sid, wid, label});
                }
            });
            menu.addSeparator();
            menu.addAction(QIcon::fromTheme(QStringLiteral("tab-close")), i18n("Close Tab…"), this, [this, mainWindow, sid, wid, name, confirm] {
                if (confirm(i18n("Close Tab"), i18n("Close the tab “%1”? The programs in its panes end.", name))) {
                    rex(mainWindow, {QStringLiteral("window"), QStringLiteral("close"), QStringLiteral("-s"), sid, wid});
                }
            });
        } else {
            menu.addSeparator();
            menu.addAction(QIcon::fromTheme(QStringLiteral("view-close")), i18n("Close Pane…"), this, [this, mainWindow, sid, id, name, confirm] {
                if (confirm(i18n("Close Pane"), i18n("Close the pane “%1”? The program in it ends.", name))) {
                    rex(mainWindow, {QStringLiteral("block"), QStringLiteral("close"), QStringLiteral("-s"), sid, id});
                }
            });
        }
    }
    menu.exec(tree->viewport()->mapToGlobal(pos));
}

void RexSidebarPlugin::step(Konsole::MainWindow *mainWindow, int delta)
{
    QStandardItemModel *model = d->sessions.model();
    const int rows = model->rowCount();
    if (rows == 0) {
        return;
    }
    const QString shown = shownBy(attachSocket(currentSession(mainWindow))).value(QStringLiteral("session_id")).toString();
    int at = -1;
    for (int r = 0; r < rows; ++r) {
        if (model->item(r)->data(RexSessions::IdRole).toString() == shown) {
            at = r;
            break;
        }
    }
    const int to = at == -1 ? (delta > 0 ? 0 : rows - 1) : (at + delta + rows) % rows;
    show(mainWindow, model->item(to)->data(RexSessions::IdRole).toString(), {}, {});
}

void RexSidebarPlugin::stepTab(Konsole::MainWindow *mainWindow, int delta)
{
    const QJsonObject shown = shownBy(attachSocket(currentSession(mainWindow)));
    const QModelIndex session = find(d->sessions.model(), {}, shown.value(QStringLiteral("session_id")).toString());
    if (!session.isValid()) {
        return;
    }
    QStringList tabs;
    for (int r = 0; r < d->sessions.model()->rowCount(session); ++r) {
        const QModelIndex idx = d->sessions.model()->index(r, 0, session);
        if (idx.data(RexSessions::KindRole).toInt() == RexSessions::TabItem) {
            tabs << idx.data(RexSessions::IdRole).toString();
        }
    }
    if (tabs.size() < 2) {
        return;
    }
    // Step from the tab asked for last if that switch is still under way, so quick presses add up.
    QString from = shown.value(QStringLiteral("window_id")).toString();
    auto pending = d->pending.constFind(mainWindow);
    if (pending != d->pending.constEnd() && !pending->until.hasExpired() && tabs.contains(pending->id)) {
        from = pending->id;
    }
    const int at = tabs.indexOf(from);
    const int n = tabs.size();
    const int to = at == -1 ? 0 : (at + delta + n) % n;
    show(mainWindow, shown.value(QStringLiteral("session_id")).toString(), tabs.at(to), {});
}

bool RexSidebarPlugin::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() != QEvent::ShortcutOverride && event->type() != QEvent::KeyPress) {
        return false;
    }
    if (!qobject_cast<Konsole::TerminalDisplay *>(watched)) {
        return false;
    }
    auto *mainWindow = qobject_cast<Konsole::MainWindow *>(static_cast<QWidget *>(watched)->window());
    const auto actions = d->rexKeys.value(mainWindow);
    if (actions.isEmpty()) {
        return false;
    }
    auto *key = static_cast<QKeyEvent *>(event);
    int code = key->key();
    Qt::KeyboardModifiers mods = key->modifiers() & ~Qt::KeypadModifier;
    if (code == Qt::Key_Backtab) { // Qt reports Shift+Tab as Backtab
        code = Qt::Key_Tab;
        mods |= Qt::ShiftModifier;
    }
    const QKeySequence pressed(QKeyCombination(mods, Qt::Key(code)));
    QAction *match = nullptr;
    for (const QPointer<QAction> &action : actions) {
        if (action && action->shortcuts().contains(pressed)) {
            match = action;
            break;
        }
    }
    // Only in a tab running rex-attach; elsewhere the key does what Konsole binds it to.
    if (!match || attachSocket(currentSession(mainWindow)).isEmpty()) {
        return false;
    }
    if (event->type() == QEvent::ShortcutOverride) {
        event->accept(); // deliver it as a key press to the terminal, where we take it, not to Konsole's shortcut
        return true;
    }
    match->trigger();
    return true;
}

#include "moc_rexsidebarplugin.cpp"
#include "rexsidebarplugin.moc"
