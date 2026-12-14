// /etc/fstab as an editable document. Lines that are not touched are kept
// byte for byte, including comments, blank lines and odd spacing.
#pragma once

#include <QString>
#include <QVector>

namespace storm {

struct FstabEntry {
    QString device, mountpoint, fstype, options = QStringLiteral("rw");
    int dump = 0, pass = 0;

    bool isSwap() const { return fstype == QLatin1String("swap"); }
    bool hasOption(const QString &name) const;
};

class Fstab {
public:
    struct Line {
        QString raw;
        bool isEntry = false;
        FstabEntry entry;
    };

    static Fstab parse(const QString &text);
    QString text() const;
    const QVector<Line> &lines() const { return lines_; }

    // One entry rendered as an fstab line (no newline), escaping whitespace.
    static QString format(const FstabEntry &e);

    // Appends an entry. Refuses a second entry for the same mount point or device.
    bool add(const FstabEntry &e, QString *error);
    // Removes the one line that reads exactly `raw`. Refuses if it is absent
    // or ambiguous, which means the file changed since it was last read.
    bool removeLine(const QString &raw, QString *error);
    // Replaces the one line that reads exactly `raw` with a new entry, in the same place.
    bool replaceLine(const QString &raw, const FstabEntry &e, QString *error);

private:
    QVector<Line> lines_;
    bool finalNewline_ = true;
};

}  // namespace storm
