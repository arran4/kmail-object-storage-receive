<!--
SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
SPDX-License-Identifier: CC-BY-SA-4.0 OR LGPL-2.1-or-later
-->

# KMail Object Storage Receive

An independent, native KDE PIM 6 receiving resource for raw email stored in Amazon S3, Cloudflare R2 or another S3-compatible object store. The aim is POP3-like delivery into an existing mail folder, not a remotely mounted mailbox or a sending transport.

**Development status.** The foundation includes maildrop key selection and a read-only S3 client for listing objects, reading metadata and downloading raw messages. The KMail receiving account and installation are planned. Do not point development builds at production mail.

## Intended use

One receiving account selects one endpoint, bucket, optional literal object key prefix, optional suffix and destination folder. Create separate KMail receiving accounts for independent maildrops. KMail's normal filtering and identity mechanisms remain responsible for mail organization. Extensionless objects are accepted by default. Nested keys are included by default; nonrecursive discovery restricts the remaining key after the literal prefix to a single level. Use a trailing slash for a directory-like prefix.

| Receiving mode | Behaviour after confirmed local delivery |
| --- | --- |
| Delete (default) | Delete the exact incoming object |
| Archive | Copy to a configured archive key/prefix and delete source only after confirmed copy |
| Remote acknowledgement | Mark received using object metadata, with a configurable acknowledgement namespace |
| Local acknowledgement | Keep source unmodified; persist received object identities locally |

Retaining objects can incur storage, retrieval, listing and metadata operation charges. Metadata acknowledgement may require additional HEAD/copy requests; a bounded in-memory cache can reduce repeated inspections but is not authoritative. Provider lifecycle rules on an archive prefix can handle retention without deleting unread incoming mail. Use unique, non-reused incoming keys, especially on providers without conditional deletion. Do not run overlapping destructive consumers. S3 versioning and storage classes may incur charges even after deletion.

No bridge migration, sending, mandatory envelope sidecars, AWS SDK, external service or mandatory shared connector library is planned. Manual and interval checks follow KDE POP3; optional notification backends are deferred.

## Building the foundation

Requires CMake, a C++20 compiler, Qt 6 Core and Qt 6 Network. Building the tests also requires Qt Test. Later resource integration will require the installed KDE PIM development packages and ECM.

```sh
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

The foundation tests cover key selection, request signing and read-only storage operations against mock servers on loopback. The README will contain tested setup instructions, example SES receipt and IAM policies, R2 Email Worker and configuration examples. User-facing documentation will be installed with the eventual package and linked from the account configuration. No automatic cloud provisioning is planned.

## References and support

- [Project record](https://github.com/arran4/projects/blob/main/content/projects/akonadi-s3-mail.md)
- [KDE POP3 resource](https://github.com/KDE/kdepim-runtime/tree/master/resources/pop3)
- [AWS SES receipt-to-S3](https://docs.aws.amazon.com/ses/latest/dg/receiving-email-action-s3.html)
- [AWS conditional deletes](https://docs.aws.amazon.com/AmazonS3/latest/userguide/conditional-deletes.html)
- [Cloudflare R2 S3 compatibility](https://developers.cloudflare.com/r2/api/s3/api/)
- [Cloudflare Email Routing](https://developers.cloudflare.com/email-routing/)
- [Issue tracker](https://github.com/arran4/kmail-object-storage-receive/issues)

Report problems through the issue tracker, without sharing credentials or private email. This is not an official KDE project. Source is original implementation; the AGPL S3 POP server is a behavioural reference only.

## Licensing

Source and tests: LGPL-2.1-or-later. CMake: BSD-2-Clause. README: CC-BY-SA-4.0 OR LGPL-2.1-or-later. Trivial ignore file: CC0-1.0. See `LICENSES/` and per-file SPDX statements. Follow [KDE licensing policy](https://community.kde.org/Policies/Licensing_Policy) and REUSE conventions. Copyright 2026 Arran Ubels; initial foundation developed with assistance from OpenAI ChatGPT.
