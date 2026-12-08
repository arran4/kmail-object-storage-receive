// SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "maildrop.h"

#include <QtTest>

using namespace Qt::StringLiterals;
using ObjectStorageMail::MaildropSelection;

class MaildropTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void selection_data()
    {
        QTest::addColumn<QString>("prefix");
        QTest::addColumn<QString>("suffix");
        QTest::addColumn<bool>("recursive");
        QTest::addColumn<QString>("key");
        QTest::addColumn<bool>("included");

        QTest::newRow("flat-extensionless") << u""_s << u""_s << true << u"abc123"_s << true;
        QTest::newRow("recipient-prefix") << u"user@example.com/"_s << u""_s << true << u"user@example.com/abc"_s << true;
        QTest::newRow("prefix-boundary") << u"user/"_s << u""_s << true << u"username/abc"_s << false;
        QTest::newRow("prefix-case-sensitive") << u"In/"_s << u""_s << true << u"in/abc"_s << false;
        QTest::newRow("literal-prefix") << u"user"_s << u""_s << true << u"username/abc"_s << true;
        QTest::newRow("nested") << u"in/"_s << u""_s << true << u"in/sub/abc"_s << true;
        QTest::newRow("nonrecursive") << u"in/"_s << u""_s << false << u"in/sub/abc"_s << false;
        QTest::newRow("nonrecursive-direct") << u"in/"_s << u""_s << false << u"in/abc"_s << true;
        QTest::newRow("root-nonrecursive") << u""_s << u""_s << false << u"in/abc"_s << false;
        QTest::newRow("suffix") << u"in/"_s << u".eml"_s << true << u"in/abc.eml"_s << true;
        QTest::newRow("suffix-case-sensitive") << u"in/"_s << u".eml"_s << true << u"in/abc.EML"_s << false;
        QTest::newRow("suffix-missing") << u"in/"_s << u".eml"_s << true << u"in/abc"_s << false;
        QTest::newRow("marker") << u"in/"_s << u""_s << true << u"in/sub/"_s << false;
        QTest::newRow("literal-prefix-itself") << u"in"_s << u""_s << true << u"in"_s << true;
        QTest::newRow("nonrecursive-literal-prefix-itself") << u"in.eml"_s << u".eml"_s << false << u"in.eml"_s << true;
        QTest::newRow("nonrecursive-exact-marker") << u"in/"_s << u""_s << false << u"in/"_s << false;
        QTest::newRow("empty-key") << u""_s << u""_s << true << u""_s << false;
        QTest::newRow("unicode") << u"收件/"_s << u""_s << true << u"收件/邮件"_s << true;
        QTest::newRow("no-unicode-normalization") << u"é/"_s << u""_s << true << u"e\u0301/mail"_s << false;
        QTest::newRow("opaque-key") << u"in/"_s << u""_s << true << u"in/../mail"_s << true;
        QTest::newRow("dot-segment-is-a-level") << u"in/"_s << u""_s << false << u"in/./mail"_s << false;
        QTest::newRow("literal-percent-escape") << u"in/"_s << u""_s << false << u"in/sub%2Fmail"_s << true;
        QTest::newRow("literal-backslash") << u"in/"_s << u""_s << false << u"in/sub\\mail"_s << true;
    }

    void selection()
    {
        QFETCH(QString, prefix);
        QFETCH(QString, suffix);
        QFETCH(bool, recursive);
        QFETCH(QString, key);
        QFETCH(bool, included);
        const MaildropSelection selection{prefix, suffix, recursive};
        QCOMPARE(selection.includes(key), included);
    }
};

QTEST_GUILESS_MAIN(MaildropTest)
#include "maildrop_test.moc"
