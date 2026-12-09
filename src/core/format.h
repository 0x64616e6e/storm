#pragma once

#include <QString>
#include <QStringList>

namespace storm {

QString humanSize(qint64 bytes);
// Display-only rendering of an argument vector; commands are never executed
// from this string.
QString quoteArgv(const QStringList &argv);

}  // namespace storm
