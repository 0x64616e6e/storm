#include "mainwindow.h"

#include "core/capabilities.h"
#include "core/format.h"
#include "core/layout.h"
#include "partitionmap.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QSortFilterProxyModel>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QStatusBar>
#include <QStyle>
#include <QSystemTrayIcon>
#include <QTabWidget>
#include <QTextBrowser>
#include <QTimer>
#include <QToolBar>
#include <QTreeView>
#include <QTreeWidget>
#include <QVBoxLayout>

using namespace storm;

static void showRunning(QTreeWidgetItem *row);
namespace {

enum { IdRole = Qt::UserRole, SearchRole = Qt::UserRole + 1, LabelRole = Qt::UserRole + 2, StartedRole = Qt::UserRole + 3 };
const char *kRed = "#d9534f", *kAmber = "#d98a0b", *kGreen = "#3fa37c";

QString esc(const QString &s) { return s.toHtmlEscaped(); }

QTreeWidget *makeTable(const QStringList &headers)
{
    auto *t = new QTreeWidget;
    t->setHeaderLabels(headers);
    t->setRootIsDecorated(false);
    t->setAlternatingRowColors(true);
    t->setUniformRowHeights(true);
    t->header()->setStretchLastSection(true);
    return t;
}

QTreeWidgetItem *addRow(QTreeWidget *t, const QStringList &cols, const QString &id = {})
{
    auto *i = new QTreeWidgetItem(t, cols);
    i->setData(0, IdRole, id);
    return i;
}

void fitColumns(QTreeWidget *t)
{
    for (int c = 0; c < t->columnCount() - 1; ++c) {
        t->resizeColumnToContents(c);
        t->setColumnWidth(c, qMin(t->columnWidth(c) + 12, 420));
    }
}

QString displayName(const Topology &t, const Node &n)
{
    if (n.kind == "disk")
        return QStringLiteral("%1 — %2").arg(n.name, humanSize(n.num("size")));
    if (n.kind == "partition") {
        const QString c = contentOf(t, n.id);
        return QStringLiteral("%1  (%2)").arg(n.name, c.isEmpty() ? n.str("type") : c);
    }
    if (n.kind == "geom")
        return QStringLiteral("%1  [%2]").arg(n.name, n.str("class"));
    if (n.kind == "pool")
        return QStringLiteral("%1 — %2").arg(n.name, n.str("state"));
    if (n.kind == "vdev")
        return QStringLiteral("%1  (%2%3)").arg(n.str("label"), n.str("type"),
                                               n.str("class") == "normal" ? QString() : ", " + n.str("class"));
    if (n.kind == "importable")
        return QStringLiteral("%1 — %2, not imported%3").arg(n.str("pool"), n.str("state"), n.attrs.value("destroyed").toBool() ? " (destroyed)" : "");
    if (n.kind == "dataset")
        return n.name.section('/', -1);
    return n.name;
}

QString kindLabel(const Node &n)
{
    static const QHash<QString, QString> map{
        {"disk", "Disk"}, {"partition", "Partition"}, {"label", "GEOM label"}, {"geom", "GEOM provider"},
        {"pool", "ZFS pool"}, {"vdev", "ZFS vdev"}, {"dataset", "ZFS dataset"}, {"snapshot", "ZFS snapshot"},
        {"mount", "Mounted filesystem"}, {"swap", "Active swap"}, {"fstab", "/etc/fstab entry"}, {"backup", "Saved partition table"}, {"elibackup", "Saved GELI metadata"},
        {"importable", "ZFS pool available for import"}};
    return map.value(n.kind, n.kind);
}

QString formatValue(const QString &key, const QJsonValue &v)
{
    static const QSet<QString> bytes{"size", "used", "avail", "refer", "alloc", "free", "total",
                                     "stripesize", "stripeoffset", "offset", "length"};
    if (bytes.contains(key)) {
        const qint64 n = v.isString() ? v.toString().toLongLong() : static_cast<qint64>(v.toDouble());
        return n < 1024 ? QStringLiteral("%1 bytes").arg(n) : QStringLiteral("%1  (%2 bytes)").arg(humanSize(n)).arg(n);
    }
    if (v.isBool())
        return v.toBool() ? "yes" : "no";
    if (v.isDouble())
        return QString::number(static_cast<qint64>(v.toDouble()));
    return v.toString();
}

// `zfs get -p` reports raw numbers; show sizes and times readably.
QString formatProperty(const QString &name, const QString &value)
{
    static const QSet<QString> bytes{
        "used", "available", "referenced", "usedbysnapshots", "usedbydataset", "usedbychildren",
        "usedbyrefreservation", "quota", "refquota", "reservation", "refreservation", "recordsize",
        "volsize", "volblocksize", "logicalused", "logicalreferenced", "written", "special_small_blocks"};
    bool numeric = false;
    const qint64 n = value.toLongLong(&numeric);
    if (!numeric)
        return value;
    if (name == "creation")
        return QDateTime::fromSecsSinceEpoch(n).toString("yyyy-MM-dd HH:mm:ss");
    if (bytes.contains(name))
        return n == 0 ? QStringLiteral("0 (none)") : n < 1024 ? value : QStringLiteral("%1  (%2 bytes)").arg(humanSize(n)).arg(n);
    return value;
}

}  // namespace

MainWindow::MainWindow(Backend *backend, QWidget *parent) : QMainWindow(parent), b_(backend)
{
    setWindowTitle("STORM — FreeBSD storage manager");
    resize(1180, 780);

    // Toolbar
    auto *bar = addToolBar("Main");
    bar->setMovable(false);
    auto *brand = new QLabel("<b>&nbsp;STORM&nbsp;&nbsp;</b>");
    bar->addWidget(brand);
    search_ = new QLineEdit;
    search_->setPlaceholderText("Search device, serial, label, UUID, pool, dataset or mount point");
    search_->setClearButtonEnabled(true);
    search_->setMaximumWidth(460);
    bar->addWidget(search_);
    bar->addAction(style()->standardIcon(QStyle::SP_BrowserReload), "Refresh", this, [this] { b_->refresh(); });
    status_ = new QLabel;
    statusBar()->addPermanentWidget(status_, 1);

    // Left: topology tree
    model_ = new QStandardItemModel(this);
    proxy_ = new QSortFilterProxyModel(this);
    proxy_->setSourceModel(model_);
    proxy_->setRecursiveFilteringEnabled(true);
    proxy_->setAutoAcceptChildRows(true);
    proxy_->setFilterRole(SearchRole);
    proxy_->setFilterCaseSensitivity(Qt::CaseInsensitive);
    tree_ = new QTreeView;
    tree_->setModel(proxy_);
    tree_->setHeaderHidden(true);
    tree_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    connect(search_, &QLineEdit::textChanged, this, [this](const QString &text) {
        proxy_->setFilterFixedString(text);
        if (!text.isEmpty())
            tree_->expandAll();
    });
    connect(tree_->selectionModel(), &QItemSelectionModel::currentChanged, this, [this](const QModelIndex &idx) {
        const QString id = idx.data(IdRole).toString();
        if (id.isEmpty() || id == current_)
            return;
        current_ = id;
        showNode();
    });

    // Right: details
    title_ = new QLabel;
    QFont tf = title_->font();
    tf.setPointSizeF(tf.pointSizeF() * 1.35);
    tf.setBold(true);
    title_->setFont(tf);
    subtitle_ = new QLabel;
    subtitle_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    tabs_ = new QTabWidget;
    tabs_->setObjectName("details");

    summary_ = makeTable({"Property", "Value"});
    tabs_->addTab(summary_, "Summary");

    structure_ = new QStackedWidget;
    structure_->addWidget(new QLabel("Nothing to show for this object."));  // 0
    {
        auto *page = new QWidget;  // 1: partitions
        auto *l = new QVBoxLayout(page);
        map_ = new PartitionMap;
        partTable_ = makeTable({"Region", "Type", "Content", "Label", "Size", "Start sector", "End sector", "Aligned"});
        l->addWidget(map_);
        l->addWidget(partTable_);
        connect(map_, &PartitionMap::regionActivated, this, &MainWindow::select);
        // Clicking free space starts "Add partition" there.
        connect(map_, &PartitionMap::freeSpaceActivated, this, [this](qint64 start) {
            for (const Action &a : actionsFor(b_->topology(), tableOwner_))
                if (a.op == "gpart.add" && a.enabled)
                    for (const QString &choice : a.params.value(0).choices)
                        if (choice.section(QLatin1Char(' '), 0, 0).toLongLong() == start)
                            startAction(a, {{"region", choice}});
        });
        connect(partTable_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem *i) {
            if (!i->data(0, IdRole).toString().isEmpty())
                select(i->data(0, IdRole).toString());
        });
    }
    structure_->addWidget(map_->parentWidget());
    vdevTree_ = makeTable({"Vdev", "Class", "State", "Read", "Write", "Cksum", "Backing device"});  // 2
    vdevTree_->setRootIsDecorated(true);
    structure_->addWidget(vdevTree_);
    {
        auto *page = new QTabWidget;  // 3: dataset
        auto *pp = new QWidget;
        auto *l = new QVBoxLayout(pp);
        propFilter_ = new QLineEdit;
        propFilter_->setPlaceholderText("Filter properties");
        propFilter_->setClearButtonEnabled(true);
        props_ = makeTable({"Property", "Effective value", "Source", "Default"});
        l->addWidget(propFilter_);
        l->addWidget(props_);
        // Editing goes through a plan like everything else: pick a property, give a value, review.
        auto *buttons = new QHBoxLayout;
        auto *change = new QPushButton("Change…");
        auto *reset = new QPushButton("Reset to inherited…");
        auto *hint = new QLabel("Select a property. The commonly changed ones are listed first.");
        hint->setWordWrap(true);
        buttons->addWidget(change);
        buttons->addWidget(reset);
        buttons->addWidget(hint, 1);
        l->addLayout(buttons);
        auto selected = [this] { return props_->currentItem() ? props_->currentItem()->text(0) : QString(); };
        auto update = [=] {
            const PropertyInfo info = datasetPropertyInfo(selected());
            const bool any = !selected().isEmpty();
            change->setEnabled(any && info.editable);
            reset->setEnabled(any && info.editable);
            hint->setText(!any ? QStringLiteral("Select a property. The commonly changed ones are listed first.") : info.hint);
        };
        update();
        connect(props_, &QTreeWidget::currentItemChanged, this, update);
        auto edit = [=] {
            const QString name = selected();
            const PropertyInfo info = datasetPropertyInfo(name);
            if (name.isEmpty() || !info.editable)
                return;
            const QString now = props_->currentItem()->data(1, IdRole).toString();
            bool ok = false;
            const QString label = QStringLiteral("%1\n\nNew value for %2:").arg(info.hint, name);
            // A fixed set of values is offered as a list that can still be typed into (compression levels, for one).
            const QString value = info.choices.isEmpty()
                ? QInputDialog::getText(this, "Change property", label, QLineEdit::Normal, now, &ok)
                : QInputDialog::getItem(this, "Change property", label, info.choices, qMax(0, info.choices.indexOf(now)), true, &ok);
            if (ok)
                b_->requestPlan("zfs.set", current_, {{"property", name}, {"value", value}});
        };
        connect(change, &QPushButton::clicked, this, edit);
        connect(props_, &QTreeWidget::itemActivated, this, edit);
        connect(reset, &QPushButton::clicked, this, [=] {
            if (!selected().isEmpty())
                b_->requestPlan("zfs.inherit", current_, {{"property", selected()}});
        });
        connect(propFilter_, &QLineEdit::textChanged, this, [this](const QString &f) {
            for (int i = 0; i < props_->topLevelItemCount(); ++i) {
                auto *it = props_->topLevelItem(i);
                it->setHidden(!f.isEmpty() && !it->text(0).contains(f, Qt::CaseInsensitive)
                              && !it->text(1).contains(f, Qt::CaseInsensitive));
            }
        });
        auto *sp = new QWidget;
        auto *sl = new QVBoxLayout(sp);
        snaps_ = makeTable({"Snapshot", "Created", "Used (unique)", "Written", "Referenced", "Holds", "Clones"});
        snaps_->headerItem()->setToolTip(2, "Space only this snapshot holds: what destroying it alone would free");
        snaps_->headerItem()->setToolTip(3, "Data written between the previous snapshot and this one");
        sl->addWidget(snaps_);
        sl->addWidget(new QLabel("Double-click a snapshot to open it: roll back, clone, hold or destroy it from its Operations tab."));
        // Snapshots are not in the tree (there can be thousands); this list is how one is opened.
        connect(snaps_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem *i) {
            select(i->data(0, IdRole).toString());
            tabs_->setCurrentIndex(4);
        });
        page->addTab(pp, "Properties");
        page->addTab(sp, "Snapshots");
        structure_->addWidget(page);
    }
    caps_ = makeTable({"Capability", "Status", "Details"});  // 4
    structure_->addWidget(caps_);
    tabs_->addTab(structure_, "Structure");

    health_ = new QTextBrowser;
    tabs_->addTab(health_, "Health");
    stack_ = makeTable({"Object", "Kind", "Relation"});
    stack_->setRootIsDecorated(true);
    connect(stack_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem *i) {
        if (!i->data(0, IdRole).toString().isEmpty())
            select(i->data(0, IdRole).toString());
    });
    tabs_->addTab(stack_, "Stack");
    auto *opsPage = new QWidget;
    opsLayout_ = new QVBoxLayout(opsPage);
    opsLayout_->setAlignment(Qt::AlignTop);
    tabs_->addTab(opsPage, "Operations");

    auto *right = new QWidget;
    auto *rl = new QVBoxLayout(right);
    rl->addWidget(title_);
    rl->addWidget(subtitle_);
    rl->addWidget(tabs_, 1);

    // Bottom: plan, jobs, warnings
    bottom_ = new QTabWidget;
    bottom_->setObjectName("panel");
    {
        auto *page = new QWidget;
        auto *l = new QHBoxLayout(page);
        planView_ = new QTextBrowser;
        planView_->setHtml("<i>No operation planned. Choose an action on the Operations tab; nothing runs until "
                           "you have reviewed its plan here.</i>");
        auto *side = new QVBoxLayout;
        showCommands_ = new QCheckBox("Show commands and exact arguments");
        confirmLabel_ = new QLabel;
        confirmLabel_->setWordWrap(true);
        confirm_ = new QLineEdit;
        exec_ = new QPushButton("Execute plan");
        discard_ = new QPushButton("Discard");
        execNote_ = new QLabel;
        execNote_->setWordWrap(true);
        for (QWidget *w : std::initializer_list<QWidget *>{showCommands_, confirmLabel_, confirm_, exec_, discard_, execNote_})
            side->addWidget(w);
        side->addStretch(1);
        auto *sideBox = new QWidget;
        sideBox->setLayout(side);
        sideBox->setFixedWidth(280);
        l->addWidget(planView_, 1);
        l->addWidget(sideBox);
        bottom_->addTab(page, "Operation plan");
        connect(showCommands_, &QCheckBox::toggled, this, &MainWindow::renderPlan);
        connect(confirm_, &QLineEdit::textChanged, this, &MainWindow::renderPlan);
        connect(discard_, &QPushButton::clicked, this, [this] {
            havePlan_ = false;
            renderPlan();
        });
        connect(exec_, &QPushButton::clicked, this, [this] {
            // Passphrases and the like are asked for now, sent with the request, and not kept.
            QJsonObject secrets;
            for (const SecretPrompt &s : plan_.secrets) {
                bool ok = false;
                const QString value = QInputDialog::getText(this, plan_.title, s.prompt, QLineEdit::Password, {}, &ok);
                if (!ok || value.isEmpty())
                    return;  // cancelled: the plan stays for another try
                if (s.confirm) {
                    const QString again = QInputDialog::getText(this, plan_.title, s.prompt + "\n\nType it once more:", QLineEdit::Password, {}, &ok);
                    if (!ok)
                        return;
                    if (again != value) {
                        statusBar()->showMessage("The two entries did not match. Nothing was started.", 15000);
                        return;
                    }
                }
                secrets[s.name] = value;
            }
            b_->execute(plan_.id, confirm_->text(), secrets);
            havePlan_ = false;
            renderPlan();
        });
    }
    {
        auto *page = new QWidget;
        auto *l = new QVBoxLayout(page);
        auto *row = new QHBoxLayout;
        cancel_ = new QPushButton("Cancel selected job");
        cancel_->setEnabled(false);
        row->addWidget(cancel_);
        row->addWidget(new QLabel("Jobs since stormd started. A step marked as not interruptible finishes before the job stops."), 1);
        jobs_ = makeTable({"Job", "State", "User", "Started", "Finished", "Detail"});
        jobs_->setRootIsDecorated(true);
        l->addLayout(row);
        l->addWidget(jobs_);
        bottom_->addTab(page, "Jobs");
        connect(jobs_, &QTreeWidget::currentItemChanged, this, &MainWindow::updateCancelButton);
        connect(cancel_, &QPushButton::clicked, this, [this] { b_->cancelJob(cancel_->property("job").toString()); });
    }
    warnings_ = makeTable({"Severity", "Warning"});
    connect(warnings_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem *i) { select(i->data(0, IdRole).toString()); });
    bottom_->addTab(warnings_, "Warnings");
    {
        // Everything stormd has ever run on this machine, read from its audit journal.
        auto *page = new QWidget;
        auto *l = new QVBoxLayout(page);
        historyFilter_ = new QLineEdit;
        historyFilter_->setPlaceholderText("Filter history by operation, device, user or outcome");
        historyFilter_->setClearButtonEnabled(true);
        history_ = makeTable({"Operation", "Outcome", "User", "Started", "Finished", "Detail"});
        history_->setRootIsDecorated(true);
        l->addWidget(historyFilter_);
        l->addWidget(history_);
        bottom_->addTab(page, "History");
        connect(historyFilter_, &QLineEdit::textChanged, this, [this](const QString &f) {
            for (int i = 0; i < history_->topLevelItemCount(); ++i) {
                QTreeWidgetItem *it = history_->topLevelItem(i);
                bool match = f.isEmpty();
                for (int c = 0; c < it->columnCount() && !match; ++c)
                    match = it->text(c).contains(f, Qt::CaseInsensitive);
                for (int s = 0; s < it->childCount() && !match; ++s)
                    match = it->child(s)->text(0).contains(f, Qt::CaseInsensitive);
                it->setHidden(!match);
            }
        });
        connect(bottom_, &QTabWidget::currentChanged, this, [this](int index) {
            if (index == 3)
                b_->requestHistory();
        });
        connect(b_, &Backend::historyReady, this, &MainWindow::showHistory);
    }

    auto *top = new QSplitter(Qt::Horizontal);
    top->addWidget(tree_);
    top->addWidget(right);
    top->setStretchFactor(1, 1);
    top->setSizes({300, 880});
    auto *main = new QSplitter(Qt::Vertical);
    main->addWidget(top);
    main->addWidget(bottom_);
    main->setStretchFactor(0, 1);
    main->setSizes({520, 230});
    setCentralWidget(main);

    connect(b_, &Backend::topologyChanged, this, [this] {
        rebuildTree();
        showWarnings();
        showNode();
    });
    connect(b_, &Backend::jobsChanged, this, &MainWindow::showJobs);
    // Keep the elapsed time of running jobs ticking between updates from the service.
    auto *tick = new QTimer(this);
    connect(tick, &QTimer::timeout, this, [this] {
        for (int i = 0; i < jobs_->topLevelItemCount(); ++i)
            if (jobs_->topLevelItem(i)->data(1, IdRole).toString() == "running")
                showRunning(jobs_->topLevelItem(i));
    });
    tick->start(1000);
    connect(b_, &Backend::statusChanged, this, [this] {
        status_->setText(b_->description());
        renderPlan();
    });
    connect(b_, &Backend::planReady, this, &MainWindow::showPlan);
    connect(b_, &Backend::propertiesReady, this, &MainWindow::showProperties);
    connect(b_, &Backend::jobSubmitted, this, [this] { bottom_->setCurrentWidget(jobs_); });
    connect(b_, &Backend::failed, this, [this](const QString &m) { statusBar()->showMessage(m, 15000); });
    status_->setText(b_->description());
    renderPlan();
    current_ = "overview:";
    rebuildTree();
    showNode();
}

// ---- Tree ------------------------------------------------------------------

QStandardItem *MainWindow::makeItem(const QString &id)
{
    const Topology &t = b_->topology();
    const Node *n = t.node(id);
    auto *item = new QStandardItem(displayName(t, *n));
    item->setData(id, IdRole);
    QStringList words{n->name, id};
    for (const char *k : {"ident", "lunid", "label", "rawuuid", "descr", "mountpoint", "guid", "aliases", "source", "path"})
        words << n->str(k);
    for (const QString &a : t.above(id))
        if (t.node(a)->kind == "mount" || t.node(a)->kind == "label")
            words << t.node(a)->name;
    item->setData(words.join(' '), SearchRole);
    QStyle::StandardPixmap px = QStyle::SP_FileIcon;
    if (n->kind == "disk") px = n->str("transport") == "USB" ? QStyle::SP_DriveFDIcon : QStyle::SP_DriveHDIcon;
    else if (n->kind == "pool") px = QStyle::SP_DriveNetIcon;
    else if (n->kind == "dataset" || n->kind == "mount") px = QStyle::SP_DirIcon;
    item->setIcon(style()->standardIcon(px));
    return item;
}

void MainWindow::addPhysical(QStandardItem *parent, const QString &id, int depth)
{
    QStandardItem *item = makeItem(id);
    parent->appendRow(item);
    if (depth > 12)
        return;
    for (const QString &a : b_->topology().above(id)) {
        const QString k = b_->topology().node(a)->kind;
        if (k == "partition" || k == "label" || k == "geom")
            addPhysical(item, a, depth + 1);
    }
}

void MainWindow::addVdevs(QStandardItem *parent, const QString &id)
{
    for (const QString &v : b_->topology().below(id)) {
        if (b_->topology().node(v)->kind != "vdev")
            continue;
        QStandardItem *item = makeItem(v);
        parent->appendRow(item);
        addVdevs(item, v);
    }
}

void MainWindow::addDatasets(QStandardItem *parent, const QString &id)
{
    for (const QString &d : b_->topology().above(id)) {
        const Topology &t = b_->topology();
        if (t.node(d)->kind != "dataset" || t.relation(id, d) == "clone")
            continue;
        QStandardItem *item = makeItem(d);
        if (t.relation(id, d) == "dataset")
            item->setText(t.node(d)->name + "  (root dataset)");
        parent->appendRow(item);
        addDatasets(item, d);
    }
}

void MainWindow::rebuildTree()
{
    const Topology &t = b_->topology();
    QSet<QString> expanded;
    const bool first = model_->rowCount() == 0 || model_->rowCount() == 1;
    std::function<void(const QModelIndex &)> collect = [&](const QModelIndex &p) {
        for (int r = 0; r < proxy_->rowCount(p); ++r) {
            const QModelIndex i = proxy_->index(r, 0, p);
            if (tree_->isExpanded(i))
                expanded << i.data(IdRole).toString();
            collect(i);
        }
    };
    collect({});

    QSignalBlocker block(tree_->selectionModel());
    model_->clear();
    auto section = [&](const QString &title, const QString &id) {
        auto *s = new QStandardItem(title);
        QFont f = s->font();
        f.setBold(true);
        s->setFont(f);
        s->setData(id, IdRole);
        s->setData(title, SearchRole);
        model_->appendRow(s);
        return s;
    };
    section("Overview", "overview:");
    QStandardItem *phys = section("Physical storage", "section:physical");
    for (const QString &d : t.ofKind("disk"))
        if (t.node(d)->str("multipath").isEmpty())  // a path of a multipath device is listed under that device
            addPhysical(phys, d, 0);
    // A multipath device is one disk reached several ways: show it once, with its paths below it.
    for (const Node &n : t.nodes()) {
        if (n.kind != "geom" || n.str("class") != "MULTIPATH")
            continue;
        addPhysical(phys, n.id, 0);
        QStandardItem *device = phys->child(phys->rowCount() - 1);
        device->setText(QStringLiteral("%1 — %2, %3 paths").arg(n.name, humanSize(n.num("size"))).arg(t.below(n.id).size()));
        for (const QString &b : t.below(n.id)) {
            QStandardItem *path = makeItem(b);
            const QString state = t.node(b)->str("pathState");
            path->setText(QStringLiteral("path: %1%2").arg(t.node(b)->name, state.isEmpty() ? QString() : " — " + state));
            device->appendRow(path);
        }
    }
    QStandardItem *zfs = section("ZFS", "section:zfs");
    for (const QString &p : t.ofKind("pool")) {
        QStandardItem *pool = makeItem(p);
        zfs->appendRow(pool);
        auto *vd = new QStandardItem("Vdevs");
        vd->setData("section:vdevs:" + p, IdRole);
        pool->appendRow(vd);
        addVdevs(vd, p);
        addDatasets(pool, p);
    }
    for (const QString &p : t.ofKind("importable"))
        zfs->appendRow(makeItem(p));
    QStandardItem *mounts = section("Mounted filesystems", "section:mounts");
    for (const QString &m : t.ofKind("mount")) {
        QStandardItem *item = makeItem(m);
        item->setText(QStringLiteral("%1  (%2)").arg(t.node(m)->name, t.node(m)->str("fstype")));
        mounts->appendRow(item);
    }
    QStandardItem *boot = section("Boot-time mounts (/etc/fstab)", "section:fstab");
    for (const QString &e : t.ofKind("fstab")) {
        QStandardItem *item = makeItem(e);
        const Node *en = t.node(e);
        item->setText(QStringLiteral("%1  (%2)%3").arg(en->name, en->str("fstype"), en->attrs.value("missing").toBool() ? "  — device missing" : ""));
        boot->appendRow(item);
    }

    std::function<void(const QModelIndex &, int)> restore = [&](const QModelIndex &p, int depth) {
        for (int r = 0; r < proxy_->rowCount(p); ++r) {
            const QModelIndex i = proxy_->index(r, 0, p);
            const QString id = i.data(IdRole).toString();
            const bool open = first ? (depth < 2 && id != "section:mounts" && id != "section:fstab") : expanded.contains(id);
            tree_->setExpanded(i, open || !search_->text().isEmpty());
            if (i.data(IdRole).toString() == current_)
                tree_->selectionModel()->setCurrentIndex(i, QItemSelectionModel::ClearAndSelect);
            restore(i, depth + 1);
        }
    };
    restore({}, 0);
}

void MainWindow::select(const QString &nodeId)
{
    if (nodeId.isEmpty() || nodeId.startsWith("meta:"))
        return;
    current_ = nodeId;
    const QModelIndexList hits = model_->match(model_->index(0, 0), IdRole, nodeId, 1, Qt::MatchExactly | Qt::MatchRecursive);
    if (!hits.isEmpty()) {
        if (!proxy_->mapFromSource(hits.first()).isValid())
            search_->clear();
        QSignalBlocker block(tree_->selectionModel());
        const QModelIndex idx = proxy_->mapFromSource(hits.first());
        tree_->selectionModel()->setCurrentIndex(idx, QItemSelectionModel::ClearAndSelect);
        tree_->scrollTo(idx);
    }
    showNode();
}

// ---- Details ---------------------------------------------------------------

void MainWindow::showNode()
{
    const Topology &t = b_->topology();
    while (QLayoutItem *it = opsLayout_->takeAt(0)) {
        delete it->widget();
        delete it;
    }
    for (QTreeWidget *w : {summary_, partTable_, vdevTree_, snaps_, stack_, caps_})
        w->clear();
    health_->clear();
    structure_->setCurrentIndex(0);
    tabs_->setTabText(1, "Structure");

    const Node *n = t.node(current_);
    if (!n) {
        // Overview and section headers.
        title_->setText("Overview");
        subtitle_->setText(b_->description());
        qint64 raw = 0;
        for (const QString &d : t.ofKind("disk"))
            raw += t.node(d)->num("size");
        addRow(summary_, {"Disks", QStringLiteral("%1, %2 raw capacity").arg(t.ofKind("disk").size()).arg(humanSize(raw))});
        addRow(summary_, {"ZFS pools", QString::number(t.ofKind("pool").size())});
        addRow(summary_, {"ZFS datasets", QString::number(t.ofKind("dataset").size())});
        addRow(summary_, {"ZFS snapshots", QString::number(t.ofKind("snapshot").size())});
        addRow(summary_, {"Mounted filesystems", QString::number(t.ofKind("mount").size())});
        addRow(summary_, {"Active swap devices", QString::number(t.ofKind("swap").size())});
        if (const Node *meta = t.node("meta:discovery")) {
            // Which kinds of label become /dev nodes is decided by kernel tunables (kern.geom.label.*.enable).
            if (!meta->str("labelsShown").isEmpty())
                addRow(summary_, {"Label kinds shown under /dev", meta->str("labelsShown")});
            if (!meta->str("labelsHidden").isEmpty())
                addRow(summary_, {"Label kinds turned off", meta->str("labelsHidden") + "  (kern.geom.label.<kind>.enable in /boot/loader.conf)"});
        }
        if (const Node *meta = t.node("meta:discovery"))
            addRow(summary_, {"Discovery", meta->attrs.value("privileged").toBool()
                                  ? "Privileged (full detail)"
                                  : "Unprivileged — filesystem signatures, CAM transport and health are unavailable"});
        for (const QJsonValue &v : b_->capabilities()) {
            const QJsonObject c = v.toObject();
            const bool ok = c["available"].toBool();
            auto *row = addRow(caps_, {c["title"].toString(), ok ? "Available" : "Not available",
                                       ok ? c["detail"].toString()
                                          : QStringLiteral("%1 → %2").arg(c["detail"].toString(), c["hint"].toString())});
            if (!ok)
                row->setForeground(1, QColor(kAmber));
        }
        fitColumns(caps_);
        fitColumns(summary_);
        structure_->setCurrentIndex(4);
        tabs_->setTabText(1, "Capabilities");
        health_->setHtml("<i>Select a disk, pool or vdev to see its health.</i>");
        opsLayout_->addWidget(new QLabel("Select an object in the tree to see what can be done with it. These apply to the whole system:"));
        showOperations("overview:");
        return;
    }
    title_->setText(QStringLiteral("%1 — %2").arg(kindLabel(*n), n->kind == "vdev" ? n->str("label") : n->kind == "importable" ? n->str("pool") : n->name));
    QStringList sub;
    if (n->num("size") > 0) sub << humanSize(n->num("size"));
    for (const char *k : {"descr", "transport", "type", "fstype"})
        if (!n->str(k).isEmpty()) sub << n->str(k);
    if (!n->str("ident").isEmpty()) sub << "serial " + n->str("ident");
    subtitle_->setText(sub.join("  ·  "));
    showSummary(*n);
    showStructure(*n);
    showHealth(*n);
    showStack(*n);
    showOperations(n->id);
}

void MainWindow::showSummary(const Node &n)
{
    const Topology &t = b_->topology();
    static const QHash<QString, QString> labels{
        {"ident", "Serial number"}, {"lunid", "WWN / LUN id"}, {"descr", "Model"}, {"size", "Size"},
        {"sectorsize", "Logical sector size"}, {"stripesize", "Physical block / stripe size"},
        {"rotationrate", "Rotation rate (0 = non-rotating)"}, {"mode", "Open counts (read/write/exclusive)"},
        {"rawuuid", "Partition UUID"}, {"rawtype", "Raw partition type"}, {"content", "Detected content"},
        {"contentSource", "Detected via"}, {"transport", "Transport"}, {"transportSource", "Transport determined by"},
        {"fstype", "Filesystem"}, {"source", "Mounted from"}, {"options", "Mount options"}, {"alloc", "Allocated"},
        {"refer", "Referenced"}, {"avail", "Available"}, {"class", "Class"}, {"aliases", "Aliases"}};
    addRow(summary_, {"Kind", kindLabel(n)});
    addRow(summary_, {"Name", n.name});
    for (auto i = n.attrs.begin(); i != n.attrs.end(); ++i) {
        if (i.key() == "health")
            continue;
        if (i.value().isObject()) {
            const QJsonObject o = i.value().toObject();
            for (auto j = o.begin(); j != o.end(); ++j)
                addRow(summary_, {i.key() + " · " + j.key(), formatValue(j.key(), j.value())});
            continue;
        }
        addRow(summary_, {labels.value(i.key(), i.key()), formatValue(i.key(), i.value())});
    }
    const QStringList mounts = mountsOf(t, n.id);
    if (!mounts.isEmpty()) {
        QStringList names;
        for (const QString &m : mounts)
            names << t.node(m)->name;
        addRow(summary_, {"Mounted at", names.join(", ")});
    }
    const QStringList boot = fstabOf(t, n.id);
    if (!boot.isEmpty()) {
        QStringList names;
        for (const QString &e : boot)
            names << t.node(e)->name;
        addRow(summary_, {"In /etc/fstab", names.join(", ")});
    }
    if (n.kind != "mount" && n.kind != "fstab" && n.kind != "snapshot" && n.kind != "dataset" && n.kind != "pool" && n.kind != "vdev"
        && n.kind != "swap" && contentOf(t, n.id).isEmpty() && !n.attrs.contains("table"))
        addRow(summary_, {"Detected content", "Unknown — not necessarily empty"});
    fitColumns(summary_);
}

void MainWindow::showStructure(const Node &n)
{
    const Topology &t = b_->topology();
    // Partition table: of this provider, or the one this partition lives in.
    QString tableOwner = n.attrs.contains("table") ? n.id : QString();
    if (tableOwner.isEmpty() && n.kind == "partition")
        for (const QString &b : t.below(n.id))
            if (t.node(b)->attrs.contains("table"))
                tableOwner = b;
    tableOwner_ = tableOwner;
    if (!tableOwner.isEmpty()) {
        const Layout l = partitionLayout(t, tableOwner);
        map_->setLayoutData(t, l, n.id);
        for (const Region &r : l.regions) {
            if (r.free) {
                addRow(partTable_, {"Free space", "", "", "", humanSize(r.bytes), QString::number(r.start), QString::number(r.end), ""});
                continue;
            }
            const Node *p = t.node(r.nodeId);
            const QString c = contentOf(t, r.nodeId);
            auto *row = addRow(partTable_, {p->name, p->str("type"), c.isEmpty() ? "unknown" : c, p->str("label"),
                                            humanSize(r.bytes), QString::number(r.start), QString::number(r.end),
                                            r.aligned ? "yes" : "no (not 4 KiB)"}, r.nodeId);
            if (!r.aligned)
                row->setForeground(7, QColor(kAmber));
        }
        fitColumns(partTable_);
        structure_->setCurrentIndex(1);
        tabs_->setTabText(1, QStringLiteral("Partitions (%1 on %2)").arg(l.scheme, t.node(tableOwner)->name));
    } else if (n.kind == "pool") {
        std::function<void(QTreeWidgetItem *, const QString &)> add = [&](QTreeWidgetItem *parent, const QString &id) {
            for (const QString &v : t.below(id)) {
                const Node *vd = t.node(v);
                if (vd->kind != "vdev")
                    continue;
                QStringList backing;
                for (const QString &b : t.below(v))
                    if (t.node(b)->kind != "vdev")
                        backing << t.node(b)->name;
                const QStringList cols{vd->str("label") + "  (" + vd->str("type") + ")", vd->str("class"), vd->str("state"),
                                       vd->str("read_errors"), vd->str("write_errors"), vd->str("checksum_errors"),
                                       backing.isEmpty() ? vd->str("path") : backing.join(", ")};
                auto *item = parent ? new QTreeWidgetItem(parent, cols) : new QTreeWidgetItem(vdevTree_, cols);
                if (vd->str("state") != "ONLINE" && vd->str("state") != "AVAIL")
                    item->setForeground(2, QColor(kRed));
                add(item, v);
            }
        };
        add(nullptr, n.id);
        vdevTree_->expandAll();
        fitColumns(vdevTree_);
        structure_->setCurrentIndex(2);
        tabs_->setTabText(1, "Vdev layout");
    } else if (n.kind == "dataset") {
        for (const QString &s : t.above(n.id)) {
            const Node *sn = t.node(s);
            if (sn->kind != "snapshot")
                continue;
            QStringList clones;
            for (const QString &c : t.above(s))
                clones << t.node(c)->name;
            addRow(snaps_, {sn->name.section('@', 1),
                            sn->num("creation") > 0 ? QDateTime::fromSecsSinceEpoch(sn->num("creation")).toString("yyyy-MM-dd HH:mm") : QString(),
                            humanSize(sn->num("used")), sn->attrs.contains("written") ? humanSize(sn->num("written")) : QString(),
                            humanSize(sn->num("refer")),
                            sn->attrs.contains("holds") ? QString::number(sn->num("holds")) : QString(), clones.join(", ")}, s);
        }
        fitColumns(snaps_);
        props_->clear();
        b_->requestProperties(n.name);
        structure_->setCurrentIndex(3);
        tabs_->setTabText(1, "Properties && snapshots");
    }
}

void MainWindow::showProperties(const QString &dataset, const QJsonArray &props)
{
    if (current_ != "dataset:" + dataset)
        return;
    props_->clear();
    // The properties people usually change come first, in a fixed order; the rest follow as ZFS lists them.
    const QStringList common = commonDatasetProperties();
    QVector<QJsonObject> ordered(common.size());
    QVector<QJsonObject> rest;
    for (const QJsonValue &v : props) {
        const int at = common.indexOf(v.toObject()["property"].toString());
        if (at >= 0)
            ordered[at] = v.toObject();
        else
            rest << v.toObject();
    }
    ordered += rest;
    for (const QJsonObject &p : ordered) {
        if (p.isEmpty())
            continue;
        QString source = p["source"].toString();
        if (source == "-") source = "read-only / not inheritable";
        else if (source == "default") source = "default (never set)";
        else if (source == "local") source = "set on this dataset";
        const QString name = p["property"].toString(), def = datasetPropertyInfo(name).defaultValue;
        auto *row = addRow(props_, {name, formatProperty(name, p["value"].toString()), source,
                                    def.isEmpty() ? QString() : formatProperty(name, def)});
        row->setData(1, IdRole, p["value"].toString());  // the raw value, for the editor
        if (p["source"].toString() == "local") {
            QFont f = row->font(1);
            f.setBold(true);
            row->setFont(1, f);
        }
        if (common.contains(p["property"].toString())) {
            QFont f = row->font(0);
            f.setBold(true);
            row->setFont(0, f);
        }
    }
    fitColumns(props_);
    emit propFilter_->textChanged(propFilter_->text());
}

void MainWindow::showHealth(const Node &n)
{
    QString html;
    auto line = [&](const QString &k, const QString &v) {
        if (!v.isEmpty())
            html += QStringLiteral("<tr><td style='padding-right:16px'><b>%1</b></td><td>%2</td></tr>").arg(esc(k), esc(v));
    };
    if (n.kind == "disk") {
        const QJsonObject h = n.attrs.value("health").toObject();
        const QString s = h["status"].toString("unknown");
        if (s == "ok") html += QStringLiteral("<h3 style='color:%1'>Healthy</h3>").arg(kGreen);
        else if (s == "warning") html += QStringLiteral("<h3 style='color:%1'>Warning</h3>").arg(kAmber);
        else if (s == "failing") html += QStringLiteral("<h3 style='color:%1'>FAILING — back up and replace this device</h3>").arg(kRed);
        else html += "<h3>Health unknown</h3><p>STORM has no health reading for this device. "
                     "<b>Unknown is not the same as healthy.</b></p>";
        html += "<table>";
        line(s == "unknown" ? "Why" : "Details", h["reason"].toString());
        line("Source", h["source"].toString());
        static const QVector<QPair<QString, QString>> metrics{
            {"temperatureC", "Temperature (°C)"}, {"powerOnHours", "Power-on hours"},
            {"percentUsed", "Rated endurance used (%)"}, {"availableSparePercent", "Available spare (%)"},
            {"mediaErrors", "Media errors"}, {"reallocatedSectors", "Reallocated sectors"},
            {"pendingSectors", "Pending sectors"}, {"uncorrectableSectors", "Uncorrectable sectors"}};
        for (const auto &m : metrics)
            if (h.contains(m.first))
                line(m.second, QString::number(static_cast<qint64>(h[m.first].toDouble())));
        html += "</table>";
    } else if (n.kind == "pool") {
        const QString st = n.str("state");
        html += QStringLiteral("<h3 style='color:%1'>%2</h3><table>").arg(st == "ONLINE" ? kGreen : kRed, esc(st));
        line("Status", n.str("status"));
        line("Recommended action", n.str("action"));
        line("Known data errors", n.str("errors"));
        line("Capacity used", n.str("capacity") + "%");
        line("Fragmentation", n.str("fragmentation") + "%");
        const QJsonObject scan = n.attrs.value("scan").toObject();
        if (scan.isEmpty())
            line("Last scrub", "No scrub or resilver has been recorded for this pool");
        line("Scrub / resilver", n.str("scanSummary"));
        for (auto i = scan.begin(); i != scan.end(); ++i)
            line("scan · " + i.key(), i.value().isString() ? i.value().toString() : i.value().toVariant().toString());
        html += "</table>";
    } else if (n.kind == "vdev") {
        const QString st = n.str("state");
        html += QStringLiteral("<h3 style='color:%1'>%2</h3><table>").arg(st == "ONLINE" ? kGreen : kRed, esc(st));
        line("Read errors", n.str("read_errors"));
        line("Write errors", n.str("write_errors"));
        line("Checksum errors", n.str("checksum_errors"));
        line("Slow I/Os", n.str("slow_ios"));
        if (!n.str("configured_ashift").isEmpty())
            line("ashift (configured / physical)", n.str("configured_ashift") + " / " + n.str("physical_ashift"));
        html += "</table>";
    } else if (n.kind == "geom" && n.attrs.contains("components")) {
        const QString st = n.str("geom.state");
        html += QStringLiteral("<h3 style='color:%1'>%2</h3><table>").arg(st == "COMPLETE" || st == "UP" || st == "OPTIMAL" ? kGreen : st.isEmpty() ? kAmber : kRed,
                                                                         esc(st.isEmpty() ? QStringLiteral("State not reported") : st));
        for (const QJsonValue &c : n.attrs.value("components").toArray()) {
            const QJsonObject member = c.toObject();
            const QString progress = member.value("synchronized").toString();
            line("Member " + member.value("name").toString(),
                 member.value("state").toString() + (progress.isEmpty() ? QString() : QStringLiteral(", rebuilding: %1 done").arg(progress)));
        }
        html += "</table>";
    } else {
        html = "<i>Health is reported for disks, pools, vdevs and GEOM arrays. See the Stack tab for what this object is built on.</i>";
    }
    for (const Warning &w : topologyWarnings(b_->topology()))
        if (w.nodeId == n.id || (n.kind == "pool" && w.nodeId.startsWith("vdev:" + n.name + '/')))
            html += QStringLiteral("<p style='color:%1'>⚠ %2</p>").arg(w.severity == "critical" ? kRed : kAmber, esc(w.text));
    health_->setHtml(html);
}

void MainWindow::showStack(const Node &n)
{
    const Topology &t = b_->topology();
    std::function<void(QTreeWidgetItem *, const QString &, bool, int)> walk =
        [&](QTreeWidgetItem *parent, const QString &id, bool up, int depth) {
            if (depth > 24)
                return;
            for (const QString &o : up ? t.above(id) : t.below(id)) {
                const Node *on = t.node(o);
                auto *item = new QTreeWidgetItem(parent, {on->kind == "vdev" ? on->str("label") : on->name, kindLabel(*on),
                                                          up ? t.relation(id, o) : t.relation(o, id)});
                item->setData(0, IdRole, o);
                walk(item, o, up, depth + 1);
            }
        };
    auto *down = new QTreeWidgetItem(stack_, {"Built on (everything this object depends on)"});
    walk(down, n.id, false, 0);
    auto *up = new QTreeWidgetItem(stack_, {"Used by (everything that depends on this object)"});
    walk(up, n.id, true, 0);
    for (QTreeWidgetItem *root : {down, up}) {
        if (root->childCount() == 0)
            new QTreeWidgetItem(root, {"— nothing —"});
        QFont f = root->font(0);
        f.setBold(true);
        root->setFont(0, f);
        root->setFirstColumnSpanned(true);
    }
    stack_->expandToDepth(2);
    fitColumns(stack_);
}

void MainWindow::showOperations(const QString &nodeId)
{
    const QVector<Action> actions = actionsFor(b_->topology(), nodeId);
    if (actions.isEmpty()) {
        opsLayout_->addWidget(new QLabel("No operations are available for this kind of object in this version of STORM."));
        return;
    }
    // Everyday actions first; the ones needing extra care sit under their own heading.
    QVector<Action> ordered;
    for (const Action &a : actions)
        if (!a.advanced)
            ordered << a;
    const int everyday = ordered.size();
    for (const Action &a : actions)
        if (a.advanced)
            ordered << a;
    for (int i = 0; i < ordered.size(); ++i) {
        const Action &a = ordered[i];
        if (i == everyday) {
            auto *heading = new QLabel("<br><b>Advanced</b> — for when the normal action cannot work. Read the plan carefully.");
            opsLayout_->addWidget(heading);
        }
        auto *row = new QWidget;
        auto *l = new QHBoxLayout(row);
        l->setContentsMargins(0, 0, 0, 0);
        auto *btn = new QPushButton(a.title + "…");
        btn->setEnabled(a.enabled);
        btn->setMinimumWidth(200);
        auto *why = new QLabel(a.enabled ? "Opens a plan for review; nothing runs yet." : a.reason);
        why->setWordWrap(true);
        l->addWidget(btn);
        l->addWidget(why, 1);
        opsLayout_->addWidget(row);
        connect(btn, &QPushButton::clicked, this, [this, a] { startAction(a); });
    }
}

void MainWindow::startAction(const Action &a, const QJsonObject &preset)
{
    QJsonObject params;
    if (!a.params.isEmpty()) {
        QDialog dlg(this);
        dlg.setWindowTitle(a.title);
        auto *form = new QFormLayout(&dlg);
        QVector<QWidget *> editors;
        for (ParamSpec p : a.params) {
            if (preset.contains(p.name))
                p.def = preset.value(p.name);
            if (p.type == "bool") {
                auto *cb = new QCheckBox(p.label);
                cb->setChecked(p.def.toBool());
                form->addRow(cb);
                editors << cb;
            } else if (p.type == "multi") {
                // Several of the choices, each with a tick box; the value is the list of ticked ones.
                auto *list = new QListWidget;
                QStringList ticked;
                for (const QJsonValue &v : p.def.toArray())
                    ticked << v.toString();
                for (const QString &choice : p.choices) {
                    auto *item = new QListWidgetItem(choice, list);
                    item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
                    item->setCheckState(ticked.contains(choice) ? Qt::Checked : Qt::Unchecked);
                }
                list->setMinimumSize(520, 160);
                form->addRow(p.label, list);
                editors << list;
            } else if (p.type == "choice") {
                auto *combo = new QComboBox;
                combo->addItems(p.choices);
                combo->setCurrentText(p.def.toString());
                form->addRow(p.label, combo);
                editors << combo;
            } else {
                QString def = p.def.toString();
                if (def == "@timestamp")
                    def = "storm-" + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
                auto *le = new QLineEdit(def);
                le->setMinimumWidth(320);
                form->addRow(p.label, le);
                editors << le;
            }
        }
        auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        box->button(QDialogButtonBox::Ok)->setText("Review plan");
        form->addRow(box);
        connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        if (dlg.exec() != QDialog::Accepted)
            return;
        for (int i = 0; i < a.params.size(); ++i) {
            if (auto *cb = qobject_cast<QCheckBox *>(editors[i]))
                params[a.params[i].name] = cb->isChecked();
            else if (auto *combo = qobject_cast<QComboBox *>(editors[i]))
                params[a.params[i].name] = combo->currentText();
            else if (auto *list = qobject_cast<QListWidget *>(editors[i])) {
                QJsonArray ticked;
                for (int row = 0; row < list->count(); ++row)
                    if (list->item(row)->checkState() == Qt::Checked)
                        ticked.append(list->item(row)->text());
                params[a.params[i].name] = ticked;
            }
            else
                params[a.params[i].name] = static_cast<QLineEdit *>(editors[i])->text().trimmed();
        }
    }
    b_->requestPlan(a.op, a.target, params);
}

// ---- Bottom pane -----------------------------------------------------------

void MainWindow::showPlan(const Plan &plan)
{
    plan_ = plan;
    havePlan_ = true;
    confirm_->clear();
    bottom_->setCurrentIndex(0);
    renderPlan();
}

void MainWindow::renderPlan()
{
    const QString cannot = b_->cannotExecuteReason();
    const bool needToken = havePlan_ && !plan_.confirmToken.isEmpty();
    confirmLabel_->setVisible(needToken);
    confirm_->setVisible(needToken);
    discard_->setEnabled(havePlan_);
    if (!havePlan_) {
        exec_->setEnabled(false);
        execNote_->setText(cannot);
        planView_->setHtml("<i>No operation planned. Choose an action on the Operations tab; nothing runs until "
                           "you have reviewed its plan here.</i>");
        return;
    }
    const Plan &p = plan_;
    QString h = QStringLiteral("<h3>%1</h3>").arg(esc(p.title));
    if (p.danger == Danger::Destructive)
        h += QStringLiteral("<p style='color:%1'><b>DESTRUCTIVE — existing data will be lost.</b></p>").arg(kRed);
    for (const QString &b : p.blockers)
        h += QStringLiteral("<p style='color:%1'><b>Cannot proceed:</b> %2</p>").arg(kRed, esc(b));
    h += "<table>";
    for (const Fact &f : p.facts)
        h += QStringLiteral("<tr><td style='padding-right:16px'><b>%1</b></td><td>%2</td></tr>").arg(esc(f.label), esc(f.value));
    h += "</table>";
    auto list = [&](const QString &title, const QStringList &items, const char *color) {
        if (items.isEmpty())
            return;
        h += QStringLiteral("<p><b>%1</b></p><ul>").arg(title);
        for (const QString &i : items)
            h += color ? QStringLiteral("<li style='color:%1'>%2</li>").arg(color, esc(i)) : QStringLiteral("<li>%1</li>").arg(esc(i));
        h += "</ul>";
    };
    list("Changes", p.changes, nullptr);
    list(QStringLiteral("Affected objects (%1)").arg(p.affected.size()), p.affected, nullptr);
    if (!p.preview.isEmpty())
        h += QStringLiteral("<p><b>Exact file change</b></p><pre>%1</pre>").arg(esc(p.preview));
    list("Warnings", p.warnings, kAmber);
    for (const Step &s : p.steps)
        if (!s.cancelSafe)
            h += QStringLiteral("<p><b>Once \"%1\" has started it cannot be cancelled.</b></p>").arg(esc(s.description));
    if (showCommands_->isChecked() && !p.steps.isEmpty()) {
        h += "<p><b>Commands, run by stormd in this order (argument vectors, no shell)</b></p><ol>";
        for (const Step &s : p.steps)
            h += QStringLiteral("<li>%1<br><code>%2</code>%3</li>").arg(esc(s.description), esc(s.argv.isEmpty() ? QStringLiteral("(no command: stormd edits the file itself, as shown above)") : quoteArgv(s.argv)),
                     s.cancelSafe ? QString() : QStringLiteral("<br><i>Cannot be interrupted once started.</i>"));
        h += "</ol>";
    }
    planView_->setHtml(h);
    confirmLabel_->setText(p.confirmPrompt);
    const bool tokenOk = !needToken || confirm_->text() == p.confirmToken;
    exec_->setEnabled(p.executable() && cannot.isEmpty() && tokenOk);
    execNote_->setText(!p.executable() ? "This plan cannot be executed; see the reasons on the left."
                       : !cannot.isEmpty() ? cannot
                       : "stormd re-checks the devices immediately before running and refuses if anything changed.");
}


void MainWindow::showWarnings()
{
    warnings_->clear();
    const QVector<Warning> ws = topologyWarnings(b_->topology());
    for (const Warning &w : ws) {
        auto *row = addRow(warnings_, {w.severity, w.text}, w.nodeId);
        row->setForeground(0, QColor(w.severity == "critical" ? kRed : w.severity == "warning" ? kAmber : kGreen));
    }
    fitColumns(warnings_);
    bottom_->setTabText(2, ws.isEmpty() ? QStringLiteral("Warnings") : QStringLiteral("Warnings (%1)").arg(ws.size()));
}

// ---- Jobs and history ------------------------------------------------------

static QString localTime(const QJsonValue &v)
{
    const QDateTime t = QDateTime::fromString(v.toString(), Qt::ISODateWithMs);
    return t.isValid() ? t.toLocalTime().toString("yyyy-MM-dd HH:mm:ss") : QString();
}

// One job with its steps and their output, as shown in both the Jobs and History tabs.
// "1 min 20 s" since the given time.
static QString elapsedSince(const QDateTime &start)
{
    const qint64 s = qMax<qint64>(0, start.secsTo(QDateTime::currentDateTimeUtc()));
    return s >= 3600 ? QStringLiteral("%1 h %2 min").arg(s / 3600).arg(s % 3600 / 60)
         : s >= 60 ? QStringLiteral("%1 min %2 s").arg(s / 60).arg(s % 60) : QStringLiteral("%1 s").arg(s);
}

// The state cell of a running job: which step it is on, and for how long it has been going.
static void showRunning(QTreeWidgetItem *row)
{
    const QDateTime started = QDateTime::fromString(row->data(1, StartedRole).toString(), Qt::ISODateWithMs);
    row->setText(1, row->data(1, LabelRole).toString() + (started.isValid() ? ", " + elapsedSince(started) : QString()));
}

static QTreeWidgetItem *addJobRow(QTreeWidget *table, const QJsonObject &j)
{
    const QString state = j["state"].toString();
    auto *row = addRow(table, {j["title"].toString(), state, j["user"].toString(), localTime(j["started"]),
                               localTime(j["finished"]), j["error"].toString()}, j["id"].toString());
    row->setData(1, IdRole, state);
    const QJsonArray steps = j["steps"].toArray();
    int running = -1;
    for (int i = 0; i < steps.size() && running < 0; ++i)
        if (!steps[i]["started"].toString().isEmpty() && steps[i]["finished"].toString().isEmpty())
            running = i;
    if (state == "running") {
        row->setData(1, LabelRole, running < 0 ? state : QStringLiteral("running, step %1 of %2").arg(running + 1).arg(steps.size()));
        row->setData(1, StartedRole, j["started"].toString());
        showRunning(row);
        if (running >= 0) {  // what the step has said last, e.g. a formatter's progress line
            const QJsonObject s = steps[running].toObject();
            const QStringList said = (s["stdout"].toString() + '\n' + s["stderr"].toString()).split(QRegularExpression("[\r\n]+"), Qt::SkipEmptyParts);
            row->setText(5, said.isEmpty() ? s["description"].toString() : said.last().simplified().left(160));
        }
    }
    row->setForeground(1, QColor(state == "succeeded" ? kGreen : state == "failed" || state == "refused" ? kRed : kAmber));
    for (const QJsonValue &sv : j["steps"].toArray()) {
        const QJsonObject s = sv.toObject();
        QStringList argv;
        for (const QJsonValue &a : s["argv"].toArray())
            argv << a.toString();
        const QString detail = !s["error"].toString().isEmpty() ? s["error"].toString()
                             : s["savedTo"].toString().isEmpty() ? QString() : "saved to " + s["savedTo"].toString();
        auto *step = new QTreeWidgetItem(row, {argv.isEmpty() ? s["description"].toString() : quoteArgv(argv),
                                               s["ran"].toBool() ? QStringLiteral("exit %1").arg(s["exitCode"].toInt()) : !s["started"].toString().isEmpty() && s["finished"].toString().isEmpty() ? "running…" : "not run",
                                               "", localTime(s["started"]), localTime(s["finished"]), detail});
        for (const char *stream : {"stdout", "stderr"})
            for (const QString &l : s[stream].toString().split('\n', Qt::SkipEmptyParts))
                new QTreeWidgetItem(step, {QStringLiteral("%1: %2").arg(stream, l)});
    }
    return row;
}

void MainWindow::showJobs()
{
    const QString selected = jobs_->currentItem() ? jobs_->currentItem()->data(0, IdRole).toString() : QString();
    jobs_->clear();
    const QJsonArray jobs = b_->jobs();
    for (int i = jobs.size() - 1; i >= 0; --i) {
        QTreeWidgetItem *row = addJobRow(jobs_, jobs[i].toObject());
        row->setExpanded(i == jobs.size() - 1);
        if (!selected.isEmpty() && row->data(0, IdRole).toString() == selected)
            jobs_->setCurrentItem(row);
    }
    // Tell the user when something they were waiting for has ended: a job that took a while,
    // or any job that ended while they were looking elsewhere.
    QHash<QString, QString> states;
    for (const QJsonValue &v : jobs) {
        const QJsonObject j = v.toObject();
        const QString id = j["id"].toString(), state = j["state"].toString(), was = jobStates_.value(id);
        states.insert(id, state);
        const bool wasActive = was == "queued" || was == "validating" || was == "running";
        const bool ended = state == "succeeded" || state == "failed" || state == "cancelled" || state == "refused";
        if (!wasActive || !ended)
            continue;
        const qint64 took = QDateTime::fromString(j["started"].toString(), Qt::ISODateWithMs)
                                .secsTo(QDateTime::fromString(j["finished"].toString(), Qt::ISODateWithMs));
        if (took >= 20 || !isActiveWindow())
            notify(QStringLiteral("%1: %2").arg(state == "succeeded" ? "Finished" : state == "failed" ? "Failed" : state == "cancelled" ? "Cancelled" : "Refused", j["title"].toString()),
                   j["error"].toString(), state == "succeeded");
    }
    jobStates_ = states;
    fitColumns(jobs_);
    bottom_->setTabText(1, jobs.isEmpty() ? QStringLiteral("Jobs") : QStringLiteral("Jobs (%1)").arg(jobs.size()));
    updateCancelButton();
    if (bottom_->currentIndex() == 3)
        b_->requestHistory();  // a job changing state is the moment the history changes
}

// A desktop notification where the desktop has a notification area; otherwise the window asks
// for attention in the task bar. Either way the status bar says it too.
void MainWindow::notify(const QString &title, const QString &text, bool good)
{
    statusBar()->showMessage(text.isEmpty() ? title : title + " — " + text, 15000);
    if (QSystemTrayIcon::isSystemTrayAvailable() && QSystemTrayIcon::supportsMessages()) {
        if (!tray_) {
            tray_ = new QSystemTrayIcon(style()->standardIcon(QStyle::SP_DriveHDIcon), this);
            tray_->setToolTip("STORM");
            connect(tray_, &QSystemTrayIcon::messageClicked, this, [this] {
                showNormal();
                raise();
                activateWindow();
                bottom_->setCurrentWidget(jobs_);
            });
        }
        tray_->show();
        tray_->showMessage(title, text, good ? QSystemTrayIcon::Information : QSystemTrayIcon::Warning, 10000);
    }
    if (!isActiveWindow())
        QApplication::alert(this);
}

// Cancel applies to the selected job (or the job a selected step belongs to), while it can still be stopped.
void MainWindow::updateCancelButton()
{
    QTreeWidgetItem *item = jobs_->currentItem();
    while (item && item->parent())
        item = item->parent();
    const QString state = item ? item->data(1, IdRole).toString() : QString();
    const bool active = state == "queued" || state == "validating" || state == "running";
    cancel_->setEnabled(active && b_->cannotExecuteReason().isEmpty());
    cancel_->setProperty("job", item ? item->data(0, IdRole) : QVariant());
}

void MainWindow::showHistory(const QJsonArray &records)
{
    history_->clear();
    for (int i = records.size() - 1; i >= 0; --i)
        addJobRow(history_, records[i].toObject());
    fitColumns(history_);
    emit historyFilter_->textChanged(historyFilter_->text());
}
