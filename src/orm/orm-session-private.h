/* orm-session-private.h
 *
 * Copyright 2025 Zach Pobiel
 *
 * This file is part of orm-glib.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef ORM_SESSION_PRIVATE_H
#define ORM_SESSION_PRIVATE_H

#include "orm-session.h"

G_BEGIN_DECLS

/*
 * What OrmQuery needs from the session to hand out the session's own
 * objects.  A query result that was not attached could be changed and
 * committed and nothing was written, because the session had never
 * heard of it (VENTURE #901).  Not installed; no API promise.
 */

G_GNUC_INTERNAL
GObject * orm_session_lookup_identity (OrmSession *self,
                                       GType       gtype,
                                       OrmValue   *primary_key);

G_GNUC_INTERNAL
void      orm_session_attach_loaded   (OrmSession *self,
                                       GObject    *object,
                                       OrmValue   *primary_key);

G_END_DECLS

#endif /* ORM_SESSION_PRIVATE_H */
