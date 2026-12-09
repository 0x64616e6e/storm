#pragma once

#include <QJsonArray>
#include <QString>

namespace storm {

// Detects which optional tools and kernel drivers are present. Each entry:
// {id, title, available, detail, hint}. `hint` says how to get a missing one.
QJsonArray detectCapabilities();

bool hasCapability(const QJsonArray &caps, const QString &id);
QString capabilityHint(const QJsonArray &caps, const QString &id);

}  // namespace storm
