#pragma once

#include "backend.h"

#include <QHash>
#include <QMainWindow>

class PartitionMap;
class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSortFilterProxyModel;
class QStackedWidget;
class QStandardItem;
class QStandardItemModel;
class QSystemTrayIcon;
class QTabWidget;
class QTextBrowser;
class QTreeView;
class QTreeWidget;
class QTreeWidgetItem;
class QVBoxLayout;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(Backend *backend, QWidget *parent = nullptr);
    void select(const QString &nodeId);

private:
    void rebuildTree();
    void addPhysical(QStandardItem *parent, const QString &id, int depth);
    void addVdevs(QStandardItem *parent, const QString &id);
    void addDatasets(QStandardItem *parent, const QString &id);
    QStandardItem *makeItem(const QString &id);
    void showNode();
    void showSummary(const storm::Node &n);
    void showStructure(const storm::Node &n);
    void showHealth(const storm::Node &n);
    void showStack(const storm::Node &n);
    void showOperations(const QString &nodeId);
    void showProperties(const QString &dataset, const QJsonArray &props);
    void showPlan(const storm::Plan &plan);
    void renderPlan();
    void showJobs();
    void updateCancelButton();
    void notify(const QString &title, const QString &text, bool good);
    QHash<QString, QString> jobStates_;  // job id -> state when last shown, to notice a job ending
    QSystemTrayIcon *tray_ = nullptr;
    void showHistory(const QJsonArray &records);
    void showWarnings();
    void startAction(const storm::Action &a, const QJsonObject &preset = {});
    QString tableOwner_;

    Backend *b_;
    QString current_;
    storm::Plan plan_;
    bool havePlan_ = false;

    QLineEdit *search_;
    QTreeView *tree_;
    QStandardItemModel *model_;
    QSortFilterProxyModel *proxy_;
    QLabel *title_, *subtitle_, *status_;
    QTabWidget *tabs_, *bottom_;
    QTreeWidget *summary_, *partTable_, *vdevTree_, *props_, *snaps_, *stack_, *jobs_, *warnings_, *caps_;
    QStackedWidget *structure_;
    PartitionMap *map_;
    QLineEdit *propFilter_, *confirm_;
    QTextBrowser *health_, *planView_;
    QVBoxLayout *opsLayout_;
    QCheckBox *showCommands_;
    QLabel *confirmLabel_, *execNote_;
    QPushButton *exec_, *discard_, *cancel_;
    QTreeWidget *history_;
    QLineEdit *historyFilter_;
};
