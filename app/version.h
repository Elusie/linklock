// version.h -- LinkLock's ONE version stamp.
//
// Everything that says a version number reads it from here: lktray.exe (its file resource and the
// window), lkctl.exe (the `version` verb and its file resource). Two places outside this file still
// have to move with it, because they are read by other people's tools and cannot include a header:
//
//   driver\lkidd\lkidd.inf    DriverVer = <date>,LK_DRIVER_VERSION   (pnputil refuses a package
//                                                                        whose number did not move)
//   installer\LinkLock.iss    #define MyAppVersion LK_VERSION_STRING  (the wizard, Add/Remove
//                                                                        Programs and the file name)
//
// Release level: alpha. The live round-trips on a working desktop (install/uninstall, link/unlink
// through the window) have not been run on a second machine yet, which is what separates alpha from
// beta - see README.md and HANDOFF.md.
#ifndef LK_VERSION_H
#define LK_VERSION_H

#define LK_RELEASE_MAJOR  0
#define LK_RELEASE_MINOR  2
#define LK_RELEASE_PATCH  10
#define LK_RELEASE_BUILD  0

// Not to be confused with LK_VERSION_MAJOR/MINOR in driver\include\lk_share.h, which is the wire
// protocol between lkctl/lktray and the driver and moves only when an IOCTL changes shape.
//
// The numbers above, written out as text: for the file resource, the window title and the wizard.
// They cannot be built from the macros (a wide string literal cannot be pasted onto a macro
// expansion), so the check below makes forgetting one of them a compile error instead of a release
// whose exe and wizard disagree - which is exactly how 0.1.1 shipped.
#if (LK_RELEASE_MAJOR * 10000 + LK_RELEASE_MINOR * 100 + LK_RELEASE_PATCH) != 210
#error "version.h: the number literals below are for 0.2.10 - move them together with the macros above"
#endif
#define LK_VERSION_STRING      "0.2.10"
#define LK_VERSION_LABEL_A     "0.2.10 alpha"
#define LK_CHANNEL_A           "alpha"

#define LK_VERSION_TEXT_W      L"0.2.10"
#define LK_VERSION_LABEL_W     L"0.2.10 alpha"

// What DriverVer says, kept here so `lkctl version` can name the package this build expects. It is
// deliberately NOT tied to the release number: 0.1.6 is app + tool only and ships the 0.1.5
// lkidd.dll unchanged (the same was true of 0.1.1, which changed lktray and lkui only).
// Re-installing a driver package whose number has not moved is a
// no-op - re-installing one whose number HAS moved takes the adapter down once. The fourth field is
// the driver rebuild counter: every change to lkidd.dll bumps it, with the date in lkidd.inf.
#define LK_DRIVER_VERSION      "0.2.1.0"

#endif // LK_VERSION_H
