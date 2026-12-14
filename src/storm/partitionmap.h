#pragma once

#include "core/layout.h"

#include <QWidget>

// Proportional strip showing a partition table, including free space.
class PartitionMap : public QWidget {
    Q_OBJECT
public:
    explicit PartitionMap(QWidget *parent = nullptr);
    void setLayoutData(const storm::Topology &t, const storm::Layout &layout, const QString &highlightId);
    QSize sizeHint() const override { return {400, 76}; }

signals:
    void regionActivated(const QString &nodeId);
    void freeSpaceActivated(qint64 startSector);

protected:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *e) override;
    bool event(QEvent *e) override;

private:
    struct Cell {
        storm::Region region;
        QString title, subtitle, tip;
        QColor color;
        QRectF rect;
    };
    void place();
    QVector<Cell> cells_;
    QString highlight_;
};
