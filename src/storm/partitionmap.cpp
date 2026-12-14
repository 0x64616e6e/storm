#include "partitionmap.h"

#include "core/format.h"

#include <QHelpEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QToolTip>

using namespace storm;

static QColor colorFor(const QString &content, const QString &type)
{
    static const QHash<QString, QColor> map{
        {"zfs-member", QColor(0x3d, 0x7e, 0xc9)}, {"ufs", QColor(0xc9, 0x6a, 0x3d)},
        {"swap", QColor(0x8a, 0x6b, 0xbf)}, {"msdosfs", QColor(0x3f, 0xa3, 0x7c)},
        {"ext2fs", QColor(0xb9, 0x8a, 0x2e)}, {"ntfs", QColor(0x2f, 0x9a, 0xb5)},
        {"cd9660", QColor(0x7d, 0x8a, 0x99)}};
    if (map.contains(content))
        return map.value(content);
    return type.contains("boot") ? QColor(0x9a, 0x5a, 0x7a) : QColor(0x6c, 0x75, 0x7d);
}

PartitionMap::PartitionMap(QWidget *parent) : QWidget(parent)
{
    setMinimumHeight(76);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void PartitionMap::setLayoutData(const Topology &t, const Layout &layout, const QString &highlightId)
{
    cells_.clear();
    highlight_ = highlightId;
    for (const Region &r : layout.regions) {
        Cell c;
        c.region = r;
        if (r.free) {
            c.title = "Free space";
            c.subtitle = humanSize(r.bytes);
            c.tip = QStringLiteral("Unallocated: %1\nSectors %2–%3").arg(humanSize(r.bytes)).arg(r.start).arg(r.end);
        } else {
            const Node *n = t.node(r.nodeId);
            const QString content = contentOf(t, r.nodeId);
            c.title = n->name;
            c.subtitle = QStringLiteral("%1 · %2").arg(content.isEmpty() ? n->str("type") : content, humanSize(r.bytes));
            c.color = colorFor(content, n->str("type"));
            c.tip = QStringLiteral("%1\nType: %2\nContent: %3\nSize: %4\nSectors %5–%6%7")
                        .arg(n->name, n->str("type"), content.isEmpty() ? QStringLiteral("unknown") : content,
                             humanSize(r.bytes)).arg(r.start).arg(r.end)
                        .arg(r.aligned ? QString() : QStringLiteral("\nNot aligned to 4 KiB"));
            if (!n->str("label").isEmpty())
                c.tip += "\nLabel: " + n->str("label");
        }
        cells_ << c;
    }
    place();
    update();
}

void PartitionMap::place()
{
    // Proportional widths, but every region stays wide enough to see and click.
    double total = 0;
    for (const Cell &c : cells_)
        total += static_cast<double>(c.region.bytes);
    QVector<double> weight;
    double sum = 0;
    for (const Cell &c : cells_) {
        weight << qMax(static_cast<double>(c.region.bytes), total * 0.10);
        sum += weight.last();
    }
    double x = 0.5;
    const double w = width() - 1.0;
    for (int i = 0; i < cells_.size(); ++i) {
        const double cw = w * weight[i] / sum;
        cells_[i].rect = QRectF(x, 0.5, cw, height() - 1.0);
        x += cw;
    }
}

void PartitionMap::paintEvent(QPaintEvent *)
{
    place();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    if (cells_.isEmpty()) {
        p.setPen(palette().color(QPalette::Disabled, QPalette::Text));
        p.drawText(rect(), Qt::AlignCenter, "No partition table");
        return;
    }
    for (const Cell &c : cells_) {
        const QRectF r = c.rect.adjusted(1, 1, -1, -1);
        if (c.region.free) {
            p.setPen(QPen(palette().color(QPalette::Mid), 1, Qt::DashLine));
            p.setBrush(QBrush(palette().color(QPalette::Mid), Qt::BDiagPattern));
        } else {
            p.setPen(c.region.nodeId == highlight_ ? QPen(palette().color(QPalette::Highlight), 3) : QPen(c.color.darker(140), 1));
            p.setBrush(c.color);
        }
        p.drawRoundedRect(r, 4, 4);
        p.setPen(c.region.free ? palette().color(QPalette::Text) : QColor(Qt::white));
        QFont f = font();
        f.setBold(true);
        p.setFont(f);
        const QRectF text = r.adjusted(6, 6, -6, -6);
        p.drawText(text, Qt::AlignLeft | Qt::AlignTop, p.fontMetrics().elidedText(c.title, Qt::ElideRight, int(text.width())));
        p.setFont(font());
        p.drawText(text, Qt::AlignLeft | Qt::AlignBottom, p.fontMetrics().elidedText(c.subtitle, Qt::ElideRight, int(text.width())));
        if (!c.region.free && !c.region.aligned)
            p.drawText(text, Qt::AlignRight | Qt::AlignTop, "⚠");
    }
}

void PartitionMap::mousePressEvent(QMouseEvent *e)
{
    for (const Cell &c : cells_) {
        if (!c.rect.contains(e->position()))
            continue;
        if (c.region.free)
            emit freeSpaceActivated(c.region.start);
        else
            emit regionActivated(c.region.nodeId);
    }
}

bool PartitionMap::event(QEvent *e)
{
    if (e->type() == QEvent::ToolTip) {
        auto *h = static_cast<QHelpEvent *>(e);
        for (const Cell &c : cells_)
            if (c.rect.contains(h->pos())) {
                QToolTip::showText(h->globalPos(), c.tip, this);
                return true;
            }
        QToolTip::hideText();
    }
    return QWidget::event(e);
}
