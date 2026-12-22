// SPDX-License-Identifier: GPL-2.0-or-later
#include "rexsessions.h"

#include <QDir>
#include <QApplication>
#include <QFont>
#include <QPalette>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStandardPaths>

#include <signal.h>
#include <sys/prctl.h>

namespace
{
QString findTool(const QString &name)
{
    // Konsole started from the app menu may not have ~/.local/bin on its PATH.
    QString path = QStandardPaths::findExecutable(name);
    if (path.isEmpty()) {
        path = QStandardPaths::findExecutable(name, {QDir::homePath() + QStringLiteral("/.local/bin"), QStringLiteral("/usr/local/bin")});
    }
    return path.isEmpty() ? name : path;
}

struct Row {
    QString id;
    QString text;
    QString name; // the label alone, without a tab's number
    RexSessions::Kind kind;
    QString sessionId;
    QString windowId;
    QList<Row> children;
};

QStandardItem *makeItem(const Row &row)
{
    auto *item = new QStandardItem(row.text);
    item->setEditable(false);
    item->setData(row.id, RexSessions::IdRole);
    item->setData(row.kind, RexSessions::KindRole);
    item->setData(row.sessionId, RexSessions::SessionIdRole);
    item->setData(row.windowId, RexSessions::WindowIdRole);
    item->setData(row.name, RexSessions::NameRole);
    item->setToolTip(row.text);
    if (row.kind == RexSessions::SessionItem) {
        item->setIcon(QIcon::fromTheme(QStringLiteral("utilities-terminal")));
        QFont bold = item->font();
        bold.setBold(true);
        item->setFont(bold);
    } else if (row.kind == RexSessions::NewTabItem) {
        item->setIcon(QIcon::fromTheme(QStringLiteral("list-add")));
        item->setForeground(QApplication::palette().color(QPalette::PlaceholderText));
    }
    return item;
}

// Makes parent's children match rows, by id, in place: views keep their expansion, selection and
// scroll position across refreshes.
void sync(QStandardItem *parent, const QList<Row> &rows)
{
    QStringList ids;
    for (const Row &r : rows) {
        ids << r.id;
    }
    for (int i = parent->rowCount() - 1; i >= 0; --i) {
        if (!ids.contains(parent->child(i)->data(RexSessions::IdRole).toString())) {
            parent->removeRow(i);
        }
    }
    for (int i = 0; i < rows.size(); ++i) {
        const Row &row = rows[i];
        int at = -1;
        for (int j = i; j < parent->rowCount(); ++j) {
            if (parent->child(j)->data(RexSessions::IdRole).toString() == row.id) {
                at = j;
                break;
            }
        }
        if (at == -1) {
            parent->insertRow(i, makeItem(row));
        } else if (at != i) {
            parent->insertRow(i, parent->takeRow(at));
        }
        QStandardItem *item = parent->child(i);
        if (item->text() != row.text) {
            item->setText(row.text);
            item->setToolTip(row.text);
        }
        item->setData(row.name, RexSessions::NameRole);
        sync(item, row.children);
    }
}
}

QString RexSessions::rexPath()
{
    static const QString path = findTool(QStringLiteral("rex"));
    return path;
}

QString RexSessions::attachPath()
{
    static const QString path = findTool(QStringLiteral("rex-attach"));
    return path;
}

RexSessions::RexSessions(QObject *parent)
    : QObject(parent)
{
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(150);
    connect(&m_debounce, &QTimer::timeout, this, &RexSessions::refresh);

    // If the event stream ends (server restart, say), start it again.
    m_restart.setSingleShot(true);
    m_restart.setInterval(3000);
    connect(&m_restart, &QTimer::timeout, this, &RexSessions::startEvents);

    // Titles and directories change without an event. A refresh is a few milliseconds.
    m_poll.setInterval(3000);
    connect(&m_poll, &QTimer::timeout, this, &RexSessions::refresh);
    m_poll.start();

    m_events.setProcessChannelMode(QProcess::SeparateChannels);
    // End the watcher with Konsole, even when Konsole is killed and never runs our destructor.
    m_events.setChildProcessModifier([] {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
    });
    connect(&m_events, &QProcess::readyReadStandardOutput, this, [this] {
        m_events.readAllStandardOutput();
        m_debounce.start();
    });
    connect(&m_events, &QProcess::finished, this, [this] {
        m_restart.start();
    });
    connect(&m_events, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            m_restart.start();
        }
    });

    startEvents();
    refresh();
}

RexSessions::~RexSessions()
{
    m_events.disconnect(this);
    m_events.kill();
    m_events.waitForFinished(500);
}

void RexSessions::startEvents()
{
    if (m_events.state() != QProcess::NotRunning) {
        return;
    }
    m_events.start(rexPath(), {QStringLiteral("events"), QStringLiteral("--json")});
    m_debounce.start(); // catch up on anything that changed while the stream was down
}

void RexSessions::refresh()
{
    if (m_tree) {
        m_refreshAgain = true;
        return;
    }
    m_tree = new QProcess(this);
    connect(m_tree, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        QProcess *p = m_tree;
        m_tree = nullptr;
        if (status == QProcess::NormalExit && code == 0) {
            m_error.clear();
            apply(p->readAllStandardOutput());
        } else {
            const QString err = QString::fromUtf8(p->readAllStandardError()).trimmed();
            m_error = err.isEmpty() ? QStringLiteral("rex-attach --tree failed") : err;
            Q_EMIT changed();
        }
        p->deleteLater();
        if (m_refreshAgain) {
            m_refreshAgain = false;
            refresh();
        }
    });
    connect(m_tree, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart || !m_tree) {
            return;
        }
        m_error = QStringLiteral("Could not run %1 (is rex-attach installed?)").arg(attachPath());
        m_tree->deleteLater();
        m_tree = nullptr;
        Q_EMIT changed();
    });
    m_tree->start(attachPath(), {QStringLiteral("--tree")});
}

void RexSessions::apply(const QByteArray &json)
{
    const QJsonArray sessions = QJsonDocument::fromJson(json).object().value(QStringLiteral("sessions")).toArray();
    QList<Row> rows;
    for (const QJsonValue &sv : sessions) {
        const QJsonObject s = sv.toObject();
        const QString sid = s.value(QStringLiteral("id")).toString();
        QString label = s.value(QStringLiteral("label")).toString();
        if (label.isEmpty()) {
            label = sid.right(6);
        }
        Row session{sid, label, s.value(QStringLiteral("label")).toString(), SessionItem, sid, {}, {}};
        const QJsonArray tabs = s.value(QStringLiteral("tabs")).toArray();
        for (int n = 0; n < tabs.size(); ++n) {
            const QJsonObject t = tabs.at(n).toObject();
            const QString wid = t.value(QStringLiteral("id")).toString();
            const QString name = t.value(QStringLiteral("name")).toString();
            Row tab{wid, QStringLiteral("%1  %2").arg(n + 1).arg(name), name, TabItem, sid, wid, {}};
            const QJsonArray panes = t.value(QStringLiteral("panes")).toArray();
            // A tab with one pane is that pane: list panes only for split tabs.
            if (panes.size() > 1) {
                for (const QJsonValue &pv : panes) {
                    const QJsonObject p = pv.toObject();
                    const QString pane = p.value(QStringLiteral("name")).toString();
                    tab.children << Row{p.value(QStringLiteral("id")).toString(), pane, pane, PaneItem, sid, wid, {}};
                }
            }
            session.children << tab;
        }
        // The session's last row opens a new tab in it.
        session.children << Row{QStringLiteral("new-tab:") + sid, QStringLiteral("New Tab"), {}, NewTabItem, sid, {}, {}};
        rows << session;
    }
    sync(m_model.invisibleRootItem(), rows);
    Q_EMIT changed();
}
