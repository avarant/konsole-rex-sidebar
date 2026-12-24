// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <pluginsystem/IKonsolePlugin.h>

#include <QJsonObject>

#include <functional>
#include <memory>

namespace Konsole
{
class MainWindow;
class Session;
class SessionController;
}

struct RexSidebarPluginPrivate;

// A dock listing Rex sessions, their tabs, and the panes of split tabs. Clicking one makes the
// rex-attach in the current Konsole tab (or another tab running rex-attach) show it, through
// rex-attach's control socket. With no rex-attach running, it opens a tab that runs one.
class RexSidebarPlugin : public Konsole::IKonsolePlugin
{
    Q_OBJECT
public:
    RexSidebarPlugin(QObject *object, const QVariantList &args);
    ~RexSidebarPlugin() override;

    void createWidgetsForMainWindow(Konsole::MainWindow *mainWindow) override;
    void activeViewChanged(Konsole::SessionController *controller, Konsole::MainWindow *mainWindow) override;
    QList<QAction *> menuBarActions(Konsole::MainWindow *mainWindow) const override;

protected:
    // Takes the Rex keys (Ctrl+Shift+T and so on) before Konsole does, in tabs running rex-attach.
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void show(Konsole::MainWindow *mainWindow, const QString &sessionId, const QString &windowId, const QString &blockId);
    void step(Konsole::MainWindow *mainWindow, int delta);
    void stepTab(Konsole::MainWindow *mainWindow, int delta);
    void syncSelection(Konsole::MainWindow *mainWindow);
    void contextMenu(Konsole::MainWindow *mainWindow, const QPoint &pos);
    void newSession(Konsole::MainWindow *mainWindow);
    void newTab(Konsole::MainWindow *mainWindow, const QString &sessionId);
    // Runs `rex ARGS`; on success calls then() with its JSON output, on failure shows the error.
    void rex(Konsole::MainWindow *mainWindow, const QStringList &args, const std::function<void(const QJsonObject &)> &then = {});

    std::unique_ptr<RexSidebarPluginPrivate> d;
};
