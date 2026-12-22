// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QStandardItemModel>
#include <QTimer>

// Rex sessions with their tabs and panes, from `rex-attach --tree`. It refreshes when `rex events`
// reports a change, and every few seconds for titles, which change without an event.
// One model is shared by every Konsole window.
class RexSessions : public QObject
{
    Q_OBJECT
public:
    enum Kind { SessionItem = 1, TabItem, PaneItem, NewTabItem };
    enum Roles { IdRole = Qt::UserRole + 1, KindRole, SessionIdRole, WindowIdRole, NameRole };

    explicit RexSessions(QObject *parent = nullptr);
    ~RexSessions() override;

    QStandardItemModel *model() { return &m_model; }
    QString error() const { return m_error; }

    static QString rexPath();
    static QString attachPath();

public Q_SLOTS:
    void refresh();

Q_SIGNALS:
    void changed();

private:
    void startEvents();
    void apply(const QByteArray &json);

    QStandardItemModel m_model;
    QProcess m_events;
    QProcess *m_tree = nullptr;
    QTimer m_debounce;
    QTimer m_restart;
    QTimer m_poll;
    QString m_error;
    bool m_refreshAgain = false;
};
