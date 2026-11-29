// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "maildrop.h"

namespace ObjectStorageMail
{
bool MaildropSelection::includes(QStringView key) const
{
    if (key.isEmpty() || key.endsWith(u'/') || !key.startsWith(prefix, Qt::CaseSensitive)) {
        return false;
    }
    const auto relative = key.sliced(prefix.size());
    if (relative.isEmpty() || (!recursive && relative.contains(u'/'))) {
        return false;
    }
    return suffix.isEmpty() || key.endsWith(suffix, Qt::CaseSensitive);
}
}
