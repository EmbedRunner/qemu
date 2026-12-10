/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DGL_ISOLATED_PEER_H
#define DGL_ISOLATED_PEER_H
#include "net/net.h"
#include "qobject/qdict.h"
#include "qom/object.h"
NetClientState *dgl_isolated_peer_create(Object *parent, QDict *cfg, const char *node);
#endif
