#include "format.h"

#include <QRegularExpression>

namespace storm {

QString humanSize(qint64 bytes)
{
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    double v = static_cast<double>(bytes);
    int u = 0;
    while (qAbs(v) >= 1024.0 && u < 6) {
        v /= 1024.0;
        ++u;
    }
    return u == 0 ? QStringLiteral("%1 B").arg(bytes)
                  : QStringLiteral("%1 %2").arg(v, 0, 'f', v < 10 ? 2 : v < 100 ? 1 : 0).arg(QLatin1String(units[u]));
}

QString quoteArgv(const QStringList &argv)
{
    static const QRegularExpression safe(QStringLiteral("^[A-Za-z0-9_@%+=:,./-]+$"));
    QStringList out;
    for (QString a : argv) {
        if (!safe.match(a).hasMatch())
            a = QLatin1Char('\'') + a.replace(QLatin1Char('\''), QLatin1String("'\\''")) + QLatin1Char('\'');
        out << a;
    }
    return out.join(QLatin1Char(' '));
}

}  // namespace storm
