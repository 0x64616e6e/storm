#include "fstab.h"

#include <QRegularExpression>
#include <QStringList>

namespace storm {

// fstab(5) writes whitespace inside a field as a backslash and three octal digits.
static QString unescape(const QString &s)
{
    QString out;
    for (int i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 3 < s.size()) {
            bool ok = false;
            const int code = s.mid(i + 1, 3).toInt(&ok, 8);
            if (ok) {
                out += QChar(code);
                i += 3;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

static QString escape(const QString &s)
{
    QString out;
    for (const QChar c : s) {
        if (c == ' ') out += "\\040";
        else if (c == '\t') out += "\\011";
        else if (c == '\\') out += "\\134";
        else out += c;
    }
    return out;
}

bool FstabEntry::hasOption(const QString &name) const
{
    return options.split(',').contains(name);
}

Fstab Fstab::parse(const QString &text)
{
    Fstab f;
    QStringList rows = text.split('\n');
    f.finalNewline_ = text.isEmpty() || text.endsWith('\n');
    if (f.finalNewline_)
        rows.removeLast();
    static const QRegularExpression space(QStringLiteral("[ \\t]+"));
    for (const QString &raw : rows) {
        Line l;
        l.raw = raw;
        const QString trimmed = raw.trimmed();
        const QStringList fields = trimmed.split(space, Qt::SkipEmptyParts);
        if (!trimmed.startsWith('#') && fields.size() >= 3) {
            l.isEntry = true;
            l.entry.device = unescape(fields[0]);
            l.entry.mountpoint = unescape(fields[1]);
            l.entry.fstype = fields[2];
            l.entry.options = fields.value(3, QStringLiteral("rw"));
            l.entry.dump = fields.value(4).toInt();
            l.entry.pass = fields.value(5).toInt();
        }
        f.lines_ << l;
    }
    return f;
}

QString Fstab::text() const
{
    QString out;
    for (int i = 0; i < lines_.size(); ++i) {
        out += lines_[i].raw;
        if (i + 1 < lines_.size() || finalNewline_)
            out += '\n';
    }
    return out;
}

QString Fstab::format(const FstabEntry &e)
{
    return QStringLiteral("%1\t%2\t%3\t%4\t%5\t%6")
        .arg(escape(e.device), escape(e.mountpoint), e.fstype, e.options).arg(e.dump).arg(e.pass);
}

bool Fstab::add(const FstabEntry &e, QString *error)
{
    for (const Line &l : lines_) {
        if (!l.isEntry)
            continue;
        if (!e.isSwap() && l.entry.mountpoint == e.mountpoint) {
            *error = QStringLiteral("/etc/fstab already has an entry for %1").arg(e.mountpoint);
            return false;
        }
        if (l.entry.device == e.device && e.device.startsWith('/')) {
            *error = QStringLiteral("/etc/fstab already has an entry for %1").arg(e.device);
            return false;
        }
    }
    Line l;
    l.raw = format(e);
    l.isEntry = true;
    l.entry = e;
    lines_ << l;
    finalNewline_ = true;
    return true;
}

bool Fstab::replaceLine(const QString &raw, const FstabEntry &e, QString *error)
{
    int found = -1, count = 0;
    for (int i = 0; i < lines_.size(); ++i)
        if (lines_[i].raw == raw) {
            found = i;
            ++count;
        }
    if (count != 1) {
        *error = count == 0 ? QStringLiteral("the entry is no longer in /etc/fstab; it was changed by something else")
                            : QStringLiteral("the entry appears more than once in /etc/fstab; edit the file by hand");
        return false;
    }
    for (int i = 0; i < lines_.size(); ++i)
        if (i != found && lines_[i].isEntry && !e.isSwap() && lines_[i].entry.mountpoint == e.mountpoint) {
            *error = QStringLiteral("/etc/fstab already has an entry for %1").arg(e.mountpoint);
            return false;
        }
    lines_[found].raw = format(e);
    lines_[found].isEntry = true;
    lines_[found].entry = e;
    return true;
}

bool Fstab::removeLine(const QString &raw, QString *error)
{
    int found = -1, count = 0;
    for (int i = 0; i < lines_.size(); ++i)
        if (lines_[i].raw == raw) {
            found = i;
            ++count;
        }
    if (count != 1) {
        *error = count == 0 ? QStringLiteral("the entry is no longer in /etc/fstab; it was changed by something else")
                            : QStringLiteral("the entry appears more than once in /etc/fstab; edit the file by hand");
        return false;
    }
    lines_.remove(found);
    return true;
}

}  // namespace storm
