/*
 *  Simple built-in image editor for Ristretto: crop and freehand drawing.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#ifndef __RSTTO_EDITOR_H__
#define __RSTTO_EDITOR_H__

#include <gtk/gtk.h>

#include "file.h"

G_BEGIN_DECLS

typedef void (*RsttoEditorDoneFunc) (GtkWidget *editor, gpointer user_data);

/* Creates an editor widget (toolbar + canvas) that can be embedded in any
 * container. @done is called when the user wants to leave the editor (Close
 * button / Escape, after confirming unsaved changes); the caller should then
 * remove and destroy the widget. Returns NULL if the image cannot be loaded. */
GtkWidget *
rstto_editor_new (RsttoFile *file,
                  RsttoEditorDoneFunc done,
                  gpointer user_data);

/* Forward a key press to the editor; returns TRUE if it was handled. */
gboolean
rstto_editor_handle_key (GtkWidget *editor,
                         GdkEventKey *event);

/* Shows a "discard unsaved edits?" dialog if there are any. Returns TRUE when
 * it is fine to continue (nothing to lose, or the user chose to discard). */
gboolean
rstto_editor_confirm_discard (GtkWidget *editor);

gboolean
rstto_editor_is_modified (GtkWidget *editor);

G_END_DECLS

#endif /* __RSTTO_EDITOR_H__ */
