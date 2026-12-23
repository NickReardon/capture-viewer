// Public keys that updates are signed with (issue #82): the main one first, then the spare. A release needs a
// signature by one of them. While there is none, the app only links to new releases.
#pragma once

#include "install.h"

#define INSTALL_PUBLIC_KEY_COUNT 0

static const InstallPublicKey install_public_keys[INSTALL_PUBLIC_KEY_COUNT + 1] = {{{0}}};
