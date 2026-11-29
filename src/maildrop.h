// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QString>
#include <QStringView>

namespace ObjectStorageMail
{
struct MaildropSelection {
    QString prefix;
    QString suffix;
    bool recursive = true;

    // Keys are opaque, case-sensitive strings, not filesystem paths.
    // Empty prefix/suffix impose no restriction. Directory marker keys are excluded.
    [[nodiscard]] bool includes(QStringView key) const;
};
}
