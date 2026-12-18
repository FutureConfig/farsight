// Farsight's version, set here and nowhere else. farsight.rc puts it in the
// exe's version resource, the viewer shows and reports it, and the updater
// reads it back out of a downloaded exe to be sure the file is the release it
// claims to be. (farsight.manifest carries a copy: a manifest cannot include
// this file.)
#ifndef FARSIGHT_VERSION_H
#define FARSIGHT_VERSION_H

#define FARSIGHT_VERSION_MAJOR 0
#define FARSIGHT_VERSION_MINOR 5
#define FARSIGHT_VERSION_PATCH 0
#define FARSIGHT_VERSION "0.5.0"
#define FARSIGHT_VERSION_FULL "0.5.0.0"   // the version resource's four-part form

#endif
