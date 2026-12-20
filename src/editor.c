/*
 *  Simple built-in image editor for Ristretto: crop and freehand drawing.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#include <config.h>

#include <math.h>
#include <string.h>

#include <gtk/gtk.h>
#include <glib/gi18n.h>

#include "editor.h"
#include "util.h"

#define MAX_UNDO      30
#define HANDLE_SIZE   10.0

typedef enum
{
    MODE_DRAW,
    MODE_ERASE,
    MODE_CROP
} EditorMode;

typedef enum
{
    DRAG_NONE,
    DRAG_DRAW,
    DRAG_NEW,
    DRAG_MOVE,
    DRAG_RESIZE
} DragKind;

typedef struct
{
    cairo_surface_t *image;
    cairo_surface_t *overlay;
} UndoEntry;

typedef struct
{
    GtkWidget       *root;
    GtkWidget       *canvas;
    GtkWidget       *color_button;
    GtkWidget       *pick_button;      /* eyedropper toggle */
    gboolean         picking;
    gboolean         hover_valid;       /* pointer is over the canvas while picking */
    gdouble          hover_cx, hover_cy;
    GtkWidget       *size_spin;
    GtkWidget       *draw_toggle;
    GtkWidget       *crop_toggle;
    GtkWidget       *apply_crop_button;
    GtkWidget       *undo_button;
    GtkWidget       *status_label;
    GtkWidget       *erase_toggle;
    GtkWidget       *redo_button;

    RsttoFile       *file;
    cairo_surface_t *image;            /* the original image (ARGB32) */
    cairo_surface_t *overlay;          /* annotation layer: strokes live here, so
                                        * the eraser only removes strokes */
    GList           *undo_stack;       /* of UndoEntry*, newest first */
    GList           *redo_stack;       /* of UndoEntry*, next redo first */
    gint             clean_depth;      /* undo depth of the last saved state, -1 if none */
    RsttoEditorDoneFunc done;
    gpointer         done_data;
    gboolean         modified;

    EditorMode       mode;

    /* view transform: canvas = image * zoom + offset */
    gdouble          zoom;
    gdouble          off_x, off_y;

    /* drawing */
    DragKind         drag;
    gdouble          last_x, last_y;      /* image coords */

    /* crop selection in image coords; valid if has_sel */
    gboolean         has_sel;
    gdouble          sel_x, sel_y, sel_w, sel_h;
    gdouble          anchor_x, anchor_y;  /* fixed corner when resizing/new */
    gdouble          grab_dx, grab_dy;    /* for moving */
    gint             handle;              /* handle being dragged (resize) */
    gdouble          ex0, ey0, ex1, ey1;  /* edges of the selection while resizing */

    /* panning (middle mouse button) */
    gboolean         panning;
    gdouble          pan_x, pan_y;
    gdouble          pan_start_x, pan_start_y, pan_orig_x, pan_orig_y;
} EditorData;


/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static cairo_surface_t *
surface_copy (cairo_surface_t *src)
{
    cairo_surface_t *dst;
    cairo_t *cr;

    dst = cairo_image_surface_create (CAIRO_FORMAT_ARGB32,
                                      cairo_image_surface_get_width (src),
                                      cairo_image_surface_get_height (src));
    cr = cairo_create (dst);
    cairo_set_source_surface (cr, src, 0, 0);
    cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint (cr);
    cairo_destroy (cr);
    return dst;
}

static inline gint img_w (EditorData *d) { return cairo_image_surface_get_width (d->image); }
static inline gint img_h (EditorData *d) { return cairo_image_surface_get_height (d->image); }

static void
canvas_to_image (EditorData *d, gdouble cx, gdouble cy, gdouble *ix, gdouble *iy)
{
    *ix = (cx - d->off_x) / d->zoom;
    *iy = (cy - d->off_y) / d->zoom;
}

static GtkWindow *
top_window (EditorData *d)
{
    GtkWidget *top = gtk_widget_get_toplevel (d->root);
    return GTK_IS_WINDOW (top) ? GTK_WINDOW (top) : NULL;
}

static void
update_ui (EditorData *d)
{
    gchar *text;

    gtk_widget_set_sensitive (d->undo_button, d->undo_stack != NULL);
    gtk_widget_set_sensitive (d->redo_button, d->redo_stack != NULL);
    gtk_widget_set_sensitive (d->apply_crop_button,
                              d->mode == MODE_CROP && d->has_sel
                              && d->sel_w >= 1 && d->sel_h >= 1);
    gtk_widget_set_visible (d->apply_crop_button, d->mode == MODE_CROP);
    gtk_widget_set_visible (d->color_button, d->mode == MODE_DRAW);
    gtk_widget_set_visible (d->pick_button, d->mode == MODE_DRAW);
    gtk_widget_set_visible (d->size_spin, d->mode == MODE_DRAW || d->mode == MODE_ERASE);

    if (d->mode == MODE_CROP && d->has_sel)
        text = g_strdup_printf (_("Image: %d x %d px   |   Selection: %d x %d px   |   Esc: close editor"),
                                img_w (d), img_h (d),
                                (gint) d->sel_w, (gint) d->sel_h);
    else
        text = g_strdup_printf (_("Image: %d x %d px   |   Esc: close editor"), img_w (d), img_h (d));
    gtk_label_set_text (GTK_LABEL (d->status_label), text);
    g_free (text);

    gtk_widget_queue_draw (d->canvas);
}

static void
undo_entry_free (UndoEntry *e)
{
    cairo_surface_destroy (e->image);
    cairo_surface_destroy (e->overlay);
    g_free (e);
}

static void
push_undo (EditorData *d)
{
    UndoEntry *e = g_new (UndoEntry, 1);

    /* a new edit throws the redo future away; if the saved state was in it,
     * the document can no longer be "clean" again */
    if (d->clean_depth > (gint) g_list_length (d->undo_stack))
        d->clean_depth = -1;
    g_list_free_full (d->redo_stack, (GDestroyNotify) undo_entry_free);
    d->redo_stack = NULL;

    e->image = surface_copy (d->image);
    e->overlay = surface_copy (d->overlay);
    d->undo_stack = g_list_prepend (d->undo_stack, e);
    if (g_list_length (d->undo_stack) > MAX_UNDO)
    {
        GList *last = g_list_last (d->undo_stack);
        undo_entry_free (last->data);
        d->undo_stack = g_list_delete_link (d->undo_stack, last);
        d->clean_depth = -1;
    }
}

/* image + annotations merged into one new surface */
static cairo_surface_t *
flatten (EditorData *d)
{
    cairo_surface_t *flat = surface_copy (d->image);
    cairo_t *cr = cairo_create (flat);

    cairo_set_source_surface (cr, d->overlay, 0, 0);
    cairo_paint (cr);
    cairo_destroy (cr);
    return flat;
}

static cairo_surface_t *
crop_surface (cairo_surface_t *src, gint x, gint y, gint w, gint h)
{
    cairo_surface_t *dst = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create (dst);

    cairo_set_source_surface (cr, src, -x, -y);
    cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint (cr);
    cairo_destroy (cr);
    return dst;
}

static void
clear_selection (EditorData *d)
{
    d->has_sel = FALSE;
    d->sel_w = d->sel_h = 0;
}

static void
normalize_selection (EditorData *d, gdouble x1, gdouble y1, gdouble x2, gdouble y2)
{
    gdouble w = img_w (d), h = img_h (d);

    x1 = CLAMP (x1, 0, w); x2 = CLAMP (x2, 0, w);
    y1 = CLAMP (y1, 0, h); y2 = CLAMP (y2, 0, h);

    d->sel_x = MIN (x1, x2);
    d->sel_y = MIN (y1, y2);
    d->sel_w = fabs (x2 - x1);
    d->sel_h = fabs (y2 - y1);
    d->has_sel = TRUE;
}

/* Returns which handle (0..7) is at canvas pos, or -1.
 * 0 TL, 1 T, 2 TR, 3 R, 4 BR, 5 B, 6 BL, 7 L */
static gint
hit_handle (EditorData *d, gdouble cx, gdouble cy)
{
    gdouble x0 = d->off_x + d->sel_x * d->zoom;
    gdouble y0 = d->off_y + d->sel_y * d->zoom;
    gdouble x1 = x0 + d->sel_w * d->zoom;
    gdouble y1 = y0 + d->sel_h * d->zoom;
    gdouble xm = (x0 + x1) / 2, ym = (y0 + y1) / 2;
    gdouble hx[8] = { x0, xm, x1, x1, x1, xm, x0, x0 };
    gdouble hy[8] = { y0, y0, y0, ym, y1, y1, y1, ym };
    gint i;

    for (i = 0; i < 8; i++)
        if (fabs (cx - hx[i]) <= HANDLE_SIZE && fabs (cy - hy[i]) <= HANDLE_SIZE)
            return i;
    return -1;
}

static void
apply_crop (EditorData *d)
{
    cairo_surface_t *dst;
    gint x, y, w, h;

    if (!d->has_sel)
        return;

    x = (gint) floor (d->sel_x);
    y = (gint) floor (d->sel_y);
    w = (gint) round (d->sel_w);
    h = (gint) round (d->sel_h);
    if (x + w > img_w (d)) w = img_w (d) - x;
    if (y + h > img_h (d)) h = img_h (d) - y;
    if (w < 1 || h < 1)
        return;

    push_undo (d);

    dst = crop_surface (d->image, x, y, w, h);
    cairo_surface_destroy (d->image);
    d->image = dst;
    dst = crop_surface (d->overlay, x, y, w, h);
    cairo_surface_destroy (d->overlay);
    d->overlay = dst;
    d->modified = TRUE;
    clear_selection (d);

    /* force re-fit of the view */
    d->zoom = 0;
    update_ui (d);
}

/* Swap the current state with the one in @from, pushing the current state on @to. */
static void
swap_state (EditorData *d, GList **from, GList **to)
{
    UndoEntry *e = (*from)->data;
    UndoEntry *cur = g_new (UndoEntry, 1);

    cur->image = d->image;
    cur->overlay = d->overlay;
    *to = g_list_prepend (*to, cur);

    d->image = e->image;
    d->overlay = e->overlay;
    g_free (e);
    *from = g_list_delete_link (*from, *from);

    clear_selection (d);
    d->zoom = 0;
    d->modified = (d->clean_depth != (gint) g_list_length (d->undo_stack));
    update_ui (d);
}

static void
do_undo (EditorData *d)
{
    if (d->undo_stack != NULL)
        swap_state (d, &d->undo_stack, &d->redo_stack);
}

static void
do_redo (EditorData *d)
{
    if (d->redo_stack != NULL)
        swap_state (d, &d->redo_stack, &d->undo_stack);
}

/* ------------------------------------------------------------------ */
/* saving                                                             */
/* ------------------------------------------------------------------ */

static const gchar *
format_for_filename (const gchar *name, gboolean *is_jpeg)
{
    gchar *lower = g_ascii_strdown (name, -1);
    const gchar *fmt = "png";

    *is_jpeg = FALSE;
    if (g_str_has_suffix (lower, ".jpg") || g_str_has_suffix (lower, ".jpeg"))
    {
        fmt = "jpeg";
        *is_jpeg = TRUE;
    }
    else if (g_str_has_suffix (lower, ".bmp"))
        fmt = "bmp";
    else if (g_str_has_suffix (lower, ".tif") || g_str_has_suffix (lower, ".tiff"))
        fmt = "tiff";
    else if (g_str_has_suffix (lower, ".ico"))
        fmt = "ico";
    g_free (lower);
    return fmt;
}

static gboolean
save_to_path (EditorData *d, const gchar *path)
{
    GdkPixbuf *pixbuf;
    GError *error = NULL;
    gboolean is_jpeg, ok;
    const gchar *fmt = format_for_filename (path, &is_jpeg);
    cairo_surface_t *flat = flatten (d);

    pixbuf = gdk_pixbuf_get_from_surface (flat, 0, 0, img_w (d), img_h (d));
    cairo_surface_destroy (flat);
    if (pixbuf == NULL)
    {
        rstto_util_dialog_error (_("Could not save the image"), NULL);
        return FALSE;
    }

    if (is_jpeg)
    {
        ok = gdk_pixbuf_save (pixbuf, path, fmt, &error, "quality", "95", NULL);
    }
    else
        ok = gdk_pixbuf_save (pixbuf, path, fmt, &error, NULL);

    g_object_unref (pixbuf);

    if (!ok)
    {
        rstto_util_dialog_error (_("Could not save the image"), error);
        g_clear_error (&error);
        return FALSE;
    }
    return TRUE;
}

static void
cb_save (GtkButton *button, EditorData *d)
{
    const gchar *path = rstto_file_get_path (d->file);
    GtkWidget *dialog;
    gint response;

    dialog = gtk_message_dialog_new (top_window (d),
                                     GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                     GTK_MESSAGE_QUESTION,
                                     GTK_BUTTONS_NONE,
                                     _("Overwrite the original image?"));
    gtk_message_dialog_format_secondary_text (GTK_MESSAGE_DIALOG (dialog),
        _("The file \"%s\" will be replaced with the edited image. "
          "Use \"Save as...\" to keep the original."),
        rstto_file_get_display_name (d->file));
    gtk_dialog_add_buttons (GTK_DIALOG (dialog),
                            _("_Cancel"), GTK_RESPONSE_CANCEL,
                            _("_Overwrite"), GTK_RESPONSE_OK,
                            NULL);
    response = gtk_dialog_run (GTK_DIALOG (dialog));
    gtk_widget_destroy (dialog);
    if (response != GTK_RESPONSE_OK)
        return;

    if (save_to_path (d, path))
    {
        d->modified = FALSE;
        d->clean_depth = (gint) g_list_length (d->undo_stack);
        rstto_file_changed (d->file);
    }
}

static void
cb_save_as (GtkButton *button, EditorData *d)
{
    GtkWidget *dialog;
    GtkFileFilter *filter;
    gchar *base, *suggested, *dot;

    dialog = gtk_file_chooser_dialog_new (_("Save edited image as"),
                                          top_window (d),
                                          GTK_FILE_CHOOSER_ACTION_SAVE,
                                          _("_Cancel"), GTK_RESPONSE_CANCEL,
                                          _("_Save"), GTK_RESPONSE_OK,
                                          NULL);
    gtk_file_chooser_set_do_overwrite_confirmation (GTK_FILE_CHOOSER (dialog), TRUE);

    filter = gtk_file_filter_new ();
    gtk_file_filter_set_name (filter, _("Images (PNG, JPEG, BMP, TIFF)"));
    gtk_file_filter_add_mime_type (filter, "image/png");
    gtk_file_filter_add_mime_type (filter, "image/jpeg");
    gtk_file_filter_add_mime_type (filter, "image/bmp");
    gtk_file_filter_add_mime_type (filter, "image/tiff");
    gtk_file_chooser_add_filter (GTK_FILE_CHOOSER (dialog), filter);

    /* suggest "<name>-edited.<ext>" next to the original */
    base = g_strdup (rstto_file_get_display_name (d->file));
    dot = strrchr (base, '.');
    if (dot != NULL)
    {
        *dot = '\0';
        suggested = g_strdup_printf ("%s-edited.%s", base, dot + 1);
    }
    else
        suggested = g_strdup_printf ("%s-edited.png", base);
    gtk_file_chooser_set_current_name (GTK_FILE_CHOOSER (dialog), suggested);
    {
        GFile *parent = g_file_get_parent (rstto_file_get_file (d->file));
        if (parent)
        {
            gtk_file_chooser_set_current_folder_file (GTK_FILE_CHOOSER (dialog), parent, NULL);
            g_object_unref (parent);
        }
    }
    g_free (base);
    g_free (suggested);

    if (gtk_dialog_run (GTK_DIALOG (dialog)) == GTK_RESPONSE_OK)
    {
        gchar *path = gtk_file_chooser_get_filename (GTK_FILE_CHOOSER (dialog));
        if (path != NULL)
        {
            if (save_to_path (d, path))
            {
                d->modified = FALSE;
                d->clean_depth = (gint) g_list_length (d->undo_stack);
            }
            g_free (path);
        }
    }
    gtk_widget_destroy (dialog);
}

/* ------------------------------------------------------------------ */
/* canvas                                                             */
/* ------------------------------------------------------------------ */

static void
fit_view (EditorData *d, gint cw, gint ch)
{
    gdouble zx = (gdouble) (cw - 20) / img_w (d);
    gdouble zy = (gdouble) (ch - 20) / img_h (d);

    d->zoom = MIN (MIN (zx, zy), 1.0);
    if (d->zoom <= 0.01)
        d->zoom = 0.01;
    d->pan_x = d->pan_y = 0;
    d->off_x = (cw - img_w (d) * d->zoom) / 2;
    d->off_y = (ch - img_h (d) * d->zoom) / 2;
}

static gboolean
sample_pixel (EditorData *d, gint x, gint y, GdkRGBA *rgba);

/* Magnifier + colour preview that follows the pointer while the eyedropper is on. */
static void
draw_loupe (EditorData *d, cairo_t *cr, gint cw, gint ch)
{
    const gdouble R = 46.0, M = 10.0;
    gdouble ix, iy, lx, ly;
    GdkRGBA c;
    gchar *hex;
    cairo_text_extents_t ext;
    gdouble bw, bh, bx, by;

    canvas_to_image (d, d->hover_cx, d->hover_cy, &ix, &iy);
    ix = floor (ix);
    iy = floor (iy);
    if (!sample_pixel (d, (gint) ix, (gint) iy, &c))
        return;

    /* place the lens up-right of the pointer, flip when near an edge */
    lx = d->hover_cx + 70;
    ly = d->hover_cy - 70;
    if (lx + R + 12 > cw) lx = d->hover_cx - 70;
    if (ly - R - 12 < 0)  ly = d->hover_cy + 70;
    if (ly + R + 40 > ch) ly = ch - R - 40;
    if (lx - R - 12 < 0)  lx = R + 12;

    /* magnified pixels */
    cairo_save (cr);
    cairo_arc (cr, lx, ly, R, 0, 2 * G_PI);
    cairo_clip (cr);
    cairo_set_source_rgb (cr, 0.12, 0.12, 0.12);
    cairo_paint (cr);
    cairo_translate (cr, lx, ly);
    cairo_scale (cr, M, M);
    cairo_translate (cr, -(ix + 0.5), -(iy + 0.5));
    cairo_set_source_surface (cr, d->image, 0, 0);
    cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_NEAREST);
    cairo_paint (cr);
    cairo_set_source_surface (cr, d->overlay, 0, 0);
    cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_NEAREST);
    cairo_paint (cr);
    cairo_restore (cr);

    /* ring in the colour that will be picked, with thin contrast edges */
    cairo_set_source_rgba (cr, c.red, c.green, c.blue, 1.0);
    cairo_set_line_width (cr, 8.0);
    cairo_arc (cr, lx, ly, R + 4.0, 0, 2 * G_PI);
    cairo_stroke (cr);
    cairo_set_source_rgba (cr, 1, 1, 1, 0.95);
    cairo_set_line_width (cr, 1.5);
    cairo_arc (cr, lx, ly, R + 8.5, 0, 2 * G_PI);
    cairo_stroke (cr);
    cairo_set_source_rgba (cr, 0, 0, 0, 0.8);
    cairo_arc (cr, lx, ly, R - 0.5, 0, 2 * G_PI);
    cairo_stroke (cr);

    /* the pixel that will be picked */
    cairo_set_line_width (cr, 2.0);
    cairo_set_source_rgb (cr, 0, 0, 0);
    cairo_rectangle (cr, lx - M / 2 - 1, ly - M / 2 - 1, M + 2, M + 2);
    cairo_stroke (cr);
    cairo_set_line_width (cr, 1.0);
    cairo_set_source_rgb (cr, 1, 1, 1);
    cairo_rectangle (cr, lx - M / 2, ly - M / 2, M, M);
    cairo_stroke (cr);

    /* hex label */
    hex = g_strdup_printf ("#%02X%02X%02X", (guint) round (c.red * 255),
                           (guint) round (c.green * 255), (guint) round (c.blue * 255));
    cairo_select_font_face (cr, "monospace", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size (cr, 13);
    cairo_text_extents (cr, hex, &ext);
    bw = ext.width + 16;
    bh = ext.height + 10;
    bx = lx - bw / 2;
    by = ly + R + 16;
    cairo_set_source_rgba (cr, 0, 0, 0, 0.8);
    cairo_rectangle (cr, bx, by, bw, bh);
    cairo_fill (cr);
    cairo_set_source_rgb (cr, 1, 1, 1);
    cairo_move_to (cr, bx + 8 - ext.x_bearing, by + 5 - ext.y_bearing);
    cairo_show_text (cr, hex);
    g_free (hex);
}

static gboolean
cb_canvas_draw (GtkWidget *widget, cairo_t *cr, EditorData *d)
{
    gint cw = gtk_widget_get_allocated_width (widget);
    gint ch = gtk_widget_get_allocated_height (widget);
    gdouble iw = img_w (d), ih = img_h (d);

    if (d->zoom <= 0)
        fit_view (d, cw, ch);
    else
    {
        /* keep image centered when it is smaller than the canvas */
        d->off_x = (cw - iw * d->zoom) / 2 + d->pan_x;
        d->off_y = (ch - ih * d->zoom) / 2 + d->pan_y;
    }

    cairo_set_source_rgb (cr, 0.18, 0.18, 0.18);
    cairo_paint (cr);

    cairo_save (cr);
    cairo_translate (cr, d->off_x, d->off_y);
    cairo_scale (cr, d->zoom, d->zoom);

    /* checkerboard behind transparent images */
    {
        gdouble s = 8.0 / d->zoom;
        gdouble x, y;
        cairo_rectangle (cr, 0, 0, iw, ih);
        cairo_clip (cr);
        cairo_set_source_rgb (cr, 0.8, 0.8, 0.8);
        cairo_paint (cr);
        cairo_set_source_rgb (cr, 0.6, 0.6, 0.6);
        for (y = 0; y < ih; y += s)
            for (x = ((gint) (y / s) % 2) * s; x < iw; x += 2 * s)
                cairo_rectangle (cr, x, y, s, s);
        cairo_fill (cr);
    }

    cairo_set_source_surface (cr, d->image, 0, 0);
    cairo_pattern_set_filter (cairo_get_source (cr),
                              d->zoom < 1.0 ? CAIRO_FILTER_BILINEAR : CAIRO_FILTER_NEAREST);
    cairo_paint (cr);
    cairo_set_source_surface (cr, d->overlay, 0, 0);
    cairo_pattern_set_filter (cairo_get_source (cr),
                              d->zoom < 1.0 ? CAIRO_FILTER_BILINEAR : CAIRO_FILTER_NEAREST);
    cairo_paint (cr);
    cairo_restore (cr);

    /* crop overlay */
    if (d->mode == MODE_CROP && d->has_sel)
    {
        gdouble x0 = d->off_x + d->sel_x * d->zoom;
        gdouble y0 = d->off_y + d->sel_y * d->zoom;
        gdouble w = d->sel_w * d->zoom;
        gdouble h = d->sel_h * d->zoom;
        gdouble ix0 = d->off_x, iy0 = d->off_y;
        gdouble ix1 = d->off_x + iw * d->zoom, iy1 = d->off_y + ih * d->zoom;
        gdouble xm = x0 + w / 2, ym = y0 + h / 2;
        gdouble hx[8] = { x0, xm, x0 + w, x0 + w, x0 + w, xm, x0, x0 };
        gdouble hy[8] = { y0, y0, y0, ym, y0 + h, y0 + h, y0 + h, ym };
        gint i;

        /* darken everything outside the selection */
        cairo_set_source_rgba (cr, 0, 0, 0, 0.55);
        cairo_rectangle (cr, ix0, iy0, ix1 - ix0, iy1 - iy0);
        cairo_rectangle (cr, x0, y0, w, h);
        cairo_set_fill_rule (cr, CAIRO_FILL_RULE_EVEN_ODD);
        cairo_fill (cr);

        /* border */
        cairo_set_source_rgb (cr, 1, 1, 1);
        cairo_set_line_width (cr, 1.0);
        cairo_rectangle (cr, x0 + 0.5, y0 + 0.5, w, h);
        cairo_stroke (cr);

        /* rule-of-thirds guides */
        cairo_set_source_rgba (cr, 1, 1, 1, 0.4);
        for (i = 1; i < 3; i++)
        {
            cairo_move_to (cr, x0 + w * i / 3, y0);
            cairo_line_to (cr, x0 + w * i / 3, y0 + h);
            cairo_move_to (cr, x0, y0 + h * i / 3);
            cairo_line_to (cr, x0 + w, y0 + h * i / 3);
        }
        cairo_stroke (cr);

        /* handles */
        for (i = 0; i < 8; i++)
        {
            cairo_rectangle (cr, hx[i] - 4, hy[i] - 4, 8, 8);
            cairo_set_source_rgb (cr, 1, 1, 1);
            cairo_fill_preserve (cr);
            cairo_set_source_rgb (cr, 0, 0, 0);
            cairo_set_line_width (cr, 1.0);
            cairo_stroke (cr);
        }
    }

    if (d->picking && d->hover_valid)
        draw_loupe (d, cr, cw, ch);

    return TRUE;
}

static void
get_brush_color (EditorData *d, GdkRGBA *rgba)
{
    gtk_color_chooser_get_rgba (GTK_COLOR_CHOOSER (d->color_button), rgba);
}

static void
draw_segment (EditorData *d, gdouble x1, gdouble y1, gdouble x2, gdouble y2)
{
    cairo_t *cr = cairo_create (d->overlay);
    GdkRGBA c;
    gdouble size = gtk_spin_button_get_value (GTK_SPIN_BUTTON (d->size_spin));

    get_brush_color (d, &c);

    if (d->mode == MODE_ERASE)
    {
        /* eraser: clears the annotation layer only, the image stays intact */
        cairo_set_operator (cr, CAIRO_OPERATOR_CLEAR);
    }
    else
    {
        cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
        cairo_set_source_rgba (cr, c.red, c.green, c.blue, c.alpha);
    }
    cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width (cr, size);
    cairo_move_to (cr, x1, y1);
    /* a zero-length segment still produces a dot with round caps */
    cairo_line_to (cr, x2 + 0.001, y2);
    cairo_stroke (cr);
    cairo_destroy (cr);
    cairo_surface_flush (d->overlay);
}

/* Colour of one pixel as it appears on screen (image + strokes). */
static gboolean
sample_pixel (EditorData *d, gint x, gint y, GdkRGBA *rgba)
{
    guint32 base, top;
    guint ba, br, bg, bb, ta, tr, tg, tb, a, r, g, b;
    const guchar *data;
    gint stride;

    if (x < 0 || y < 0 || x >= img_w (d) || y >= img_h (d))
        return FALSE;

    cairo_surface_flush (d->image);
    cairo_surface_flush (d->overlay);

    data = cairo_image_surface_get_data (d->image);
    stride = cairo_image_surface_get_stride (d->image);
    base = *(const guint32 *) (data + (gsize) y * stride + (gsize) x * 4);
    data = cairo_image_surface_get_data (d->overlay);
    stride = cairo_image_surface_get_stride (d->overlay);
    top = *(const guint32 *) (data + (gsize) y * stride + (gsize) x * 4);

    ba = base >> 24; br = (base >> 16) & 0xff; bg = (base >> 8) & 0xff; bb = base & 0xff;
    ta = top >> 24;  tr = (top >> 16) & 0xff;  tg = (top >> 8) & 0xff;  tb = top & 0xff;

    /* premultiplied "over" */
    a = ta + ba * (255 - ta) / 255;
    r = tr + br * (255 - ta) / 255;
    g = tg + bg * (255 - ta) / 255;
    b = tb + bb * (255 - ta) / 255;
    if (a > 0 && a < 255)   /* un-premultiply */
    {
        r = MIN (255, r * 255 / a);
        g = MIN (255, g * 255 / a);
        b = MIN (255, b * 255 / a);
    }

    rgba->red = r / 255.0;
    rgba->green = g / 255.0;
    rgba->blue = b / 255.0;
    rgba->alpha = 1.0;
    return TRUE;
}

/* Eyedropper: take the colour under the pointer. */
static gboolean
pick_color_at (EditorData *d, gdouble ix, gdouble iy)
{
    GdkRGBA rgba;

    if (!sample_pixel (d, (gint) floor (ix), (gint) floor (iy), &rgba))
        return FALSE;

    gtk_color_chooser_set_rgba (GTK_COLOR_CHOOSER (d->color_button), &rgba);
    return TRUE;
}

static gboolean
cb_canvas_button_press (GtkWidget *widget, GdkEventButton *ev, EditorData *d)
{
    gdouble ix, iy;

    if (ev->button == 2 || ev->button == 3)
    {
        d->panning = TRUE;
        d->pan_start_x = ev->x;
        d->pan_start_y = ev->y;
        d->pan_orig_x = d->pan_x;
        d->pan_orig_y = d->pan_y;
        return TRUE;
    }

    if (ev->button != 1)
        return FALSE;

    canvas_to_image (d, ev->x, ev->y, &ix, &iy);

    if (d->picking)
    {
        if (pick_color_at (d, ix, iy))
            gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (d->pick_button), FALSE);
        return TRUE;
    }

    if (d->mode == MODE_DRAW || d->mode == MODE_ERASE)
    {
        push_undo (d);
        d->modified = TRUE;
        d->drag = DRAG_DRAW;
        d->last_x = ix;
        d->last_y = iy;
        draw_segment (d, ix, iy, ix, iy);
        update_ui (d);
        return TRUE;
    }

    /* crop mode */
    if (d->has_sel)
    {
        gint h = hit_handle (d, ev->x, ev->y);
        if (h >= 0)
        {
            d->handle = h;
            d->ex0 = d->sel_x;
            d->ey0 = d->sel_y;
            d->ex1 = d->sel_x + d->sel_w;
            d->ey1 = d->sel_y + d->sel_h;
            d->drag = DRAG_RESIZE;
            return TRUE;
        }
        if (ix >= d->sel_x && ix <= d->sel_x + d->sel_w &&
            iy >= d->sel_y && iy <= d->sel_y + d->sel_h)
        {
            d->drag = DRAG_MOVE;
            d->grab_dx = ix - d->sel_x;
            d->grab_dy = iy - d->sel_y;
            return TRUE;
        }
    }

    d->drag = DRAG_NEW;
    d->anchor_x = CLAMP (ix, 0, img_w (d));
    d->anchor_y = CLAMP (iy, 0, img_h (d));
    d->has_sel = FALSE;
    d->sel_w = d->sel_h = 0;
    update_ui (d);
    return TRUE;
}

static gboolean
cb_canvas_motion (GtkWidget *widget, GdkEventMotion *ev, EditorData *d)
{
    gdouble ix, iy;

    if (d->panning)
    {
        d->pan_x = d->pan_orig_x + (ev->x - d->pan_start_x);
        d->pan_y = d->pan_orig_y + (ev->y - d->pan_start_y);
        gtk_widget_queue_draw (d->canvas);
        return TRUE;
    }

    if (d->picking)
    {
        d->hover_valid = TRUE;
        d->hover_cx = ev->x;
        d->hover_cy = ev->y;
        gtk_widget_queue_draw (d->canvas);
    }

    canvas_to_image (d, ev->x, ev->y, &ix, &iy);

    switch (d->drag)
    {
        case DRAG_DRAW:
            draw_segment (d, d->last_x, d->last_y, ix, iy);
            d->last_x = ix;
            d->last_y = iy;
            gtk_widget_queue_draw (d->canvas);
            break;

        case DRAG_NEW:
            normalize_selection (d, d->anchor_x, d->anchor_y, ix, iy);
            update_ui (d);
            break;

        case DRAG_RESIZE:
        {
            gint h = d->handle;
            gdouble cx = CLAMP (ix, 0, img_w (d)), cy = CLAMP (iy, 0, img_h (d));

            if (h == 0 || h == 6 || h == 7) d->ex0 = cx;   /* left edge */
            if (h == 2 || h == 3 || h == 4) d->ex1 = cx;   /* right edge */
            if (h == 0 || h == 1 || h == 2) d->ey0 = cy;   /* top edge */
            if (h == 4 || h == 5 || h == 6) d->ey1 = cy;   /* bottom edge */
            normalize_selection (d, d->ex0, d->ey0, d->ex1, d->ey1);
            update_ui (d);
            break;
        }

        case DRAG_MOVE:
        {
            gdouble nx = ix - d->grab_dx, ny = iy - d->grab_dy;
            d->sel_x = CLAMP (nx, 0, img_w (d) - d->sel_w);
            d->sel_y = CLAMP (ny, 0, img_h (d) - d->sel_h);
            update_ui (d);
            break;
        }

        default:
        {
            /* cursor feedback */
            GdkWindow *win = gtk_widget_get_window (widget);
            const gchar *name = (d->mode != MODE_CROP) ? "crosshair" : "default";
            if (d->mode == MODE_CROP && d->has_sel)
            {
                gint h = hit_handle (d, ev->x, ev->y);
                static const gchar *names[8] = { "nw-resize", "n-resize", "ne-resize", "e-resize",
                                                 "se-resize", "s-resize", "sw-resize", "w-resize" };
                if (h >= 0)
                    name = names[h];
                else if (ix >= d->sel_x && ix <= d->sel_x + d->sel_w &&
                         iy >= d->sel_y && iy <= d->sel_y + d->sel_h)
                    name = "move";
                else
                    name = "crosshair";
            }
            else if (d->mode == MODE_CROP)
                name = "crosshair";
            if (win != NULL)
            {
                GdkCursor *cursor = gdk_cursor_new_from_name (gdk_window_get_display (win), name);
                gdk_window_set_cursor (win, cursor);
                if (cursor)
                    g_object_unref (cursor);
            }
            break;
        }
    }
    return TRUE;
}

static gboolean
cb_canvas_button_release (GtkWidget *widget, GdkEventButton *ev, EditorData *d)
{
    if (ev->button == 2 || ev->button == 3)
    {
        d->panning = FALSE;
        return TRUE;
    }

    if (ev->button != 1)
        return FALSE;

    if (d->drag == DRAG_NEW && (d->sel_w < 2 || d->sel_h < 2))
        clear_selection (d);

    d->drag = DRAG_NONE;
    update_ui (d);
    return TRUE;
}

static gboolean
cb_canvas_scroll (GtkWidget *widget, GdkEventScroll *ev, EditorData *d)
{
    gdouble ix, iy, factor;

    if (!(ev->state & GDK_CONTROL_MASK))
        return FALSE;

    if (ev->direction == GDK_SCROLL_UP)
        factor = 1.15;
    else if (ev->direction == GDK_SCROLL_DOWN)
        factor = 1.0 / 1.15;
    else
        return FALSE;

    canvas_to_image (d, ev->x, ev->y, &ix, &iy);
    d->zoom = CLAMP (d->zoom * factor, 0.05, 32.0);
    gtk_widget_queue_draw (d->canvas);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* toolbar callbacks                                                  */
/* ------------------------------------------------------------------ */

static void
cb_pick_toggled (GtkToggleButton *button, EditorData *d)
{
    d->picking = gtk_toggle_button_get_active (button);
    d->hover_valid = FALSE;
    gtk_widget_queue_draw (d->canvas);
}

static gboolean
cb_canvas_leave (GtkWidget *widget, GdkEventCrossing *ev, EditorData *d)
{
    d->hover_valid = FALSE;
    gtk_widget_queue_draw (d->canvas);
    return FALSE;
}

static void
set_mode (EditorData *d, EditorMode mode)
{
    d->mode = mode;
    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (d->pick_button), FALSE);
    if (mode != MODE_CROP)
        clear_selection (d);
    update_ui (d);
}

static void
cb_mode_draw (GtkToggleButton *button, EditorData *d)
{
    if (gtk_toggle_button_get_active (button))
        set_mode (d, MODE_DRAW);
}

static void
cb_mode_erase (GtkToggleButton *button, EditorData *d)
{
    if (gtk_toggle_button_get_active (button))
        set_mode (d, MODE_ERASE);
}

static void
cb_mode_crop (GtkToggleButton *button, EditorData *d)
{
    if (gtk_toggle_button_get_active (button))
        set_mode (d, MODE_CROP);
}

static void cb_apply_crop (GtkButton *b, EditorData *d) { apply_crop (d); }
static void cb_undo (GtkButton *b, EditorData *d) { do_undo (d); }
static void cb_redo (GtkButton *b, EditorData *d) { do_redo (d); }

static void
cb_zoom_fit (GtkButton *b, EditorData *d)
{
    d->zoom = 0;
    d->pan_x = d->pan_y = 0;
    gtk_widget_queue_draw (d->canvas);
}

static void
cb_zoom_100 (GtkButton *b, EditorData *d)
{
    d->zoom = 1.0;
    gtk_widget_queue_draw (d->canvas);
}

/* Returns TRUE if it is fine to throw away the current state. */
static gboolean
confirm_discard (EditorData *d)
{
    if (d->modified)
    {
        GtkWidget *dialog = gtk_message_dialog_new (top_window (d),
                                                    GTK_DIALOG_MODAL,
                                                    GTK_MESSAGE_WARNING,
                                                    GTK_BUTTONS_NONE,
                                                    _("This image has unsaved edits. Discard them?"));
        gtk_dialog_add_buttons (GTK_DIALOG (dialog),
                                _("_Keep editing"), GTK_RESPONSE_CANCEL,
                                _("_Discard"), GTK_RESPONSE_OK,
                                NULL);
        gint r = gtk_dialog_run (GTK_DIALOG (dialog));
        gtk_widget_destroy (dialog);
        if (r != GTK_RESPONSE_OK)
            return FALSE;
    }
    return TRUE;
}

/* Ask for confirmation if needed and leave the editor. */
static void
request_close (EditorData *d)
{
    if (!confirm_discard (d))
        return;

    if (d->done != NULL)
        d->done (d->root, d->done_data);
}

gboolean
rstto_editor_handle_key (GtkWidget *editor, GdkEventKey *ev)
{
    EditorData *d = g_object_get_data (G_OBJECT (editor), "rstto-editor-data");

    if (d == NULL)
        return FALSE;

    if ((ev->state & GDK_CONTROL_MASK)
        && ((ev->keyval == GDK_KEY_y || ev->keyval == GDK_KEY_Y)
            || ((ev->state & GDK_SHIFT_MASK) && (ev->keyval == GDK_KEY_z || ev->keyval == GDK_KEY_Z))))
    {
        do_redo (d);
        return TRUE;
    }
    if ((ev->state & GDK_CONTROL_MASK) && (ev->keyval == GDK_KEY_z || ev->keyval == GDK_KEY_Z))
    {
        do_undo (d);
        return TRUE;
    }
    if ((ev->state & GDK_CONTROL_MASK) && (ev->keyval == GDK_KEY_s || ev->keyval == GDK_KEY_S))
    {
        cb_save (NULL, d);
        return TRUE;
    }
    if (d->mode == MODE_CROP && (ev->keyval == GDK_KEY_Return || ev->keyval == GDK_KEY_KP_Enter))
    {
        apply_crop (d);
        return TRUE;
    }
    if (ev->keyval == GDK_KEY_Escape)
    {
        if (d->mode == MODE_CROP && d->has_sel)
        {
            clear_selection (d);
            update_ui (d);
            return TRUE;
        }
        request_close (d);
        return TRUE;
    }
    return FALSE;
}

gboolean
rstto_editor_confirm_discard (GtkWidget *editor)
{
    EditorData *d = g_object_get_data (G_OBJECT (editor), "rstto-editor-data");

    return d == NULL || confirm_discard (d);
}

gboolean
rstto_editor_is_modified (GtkWidget *editor)
{
    EditorData *d = g_object_get_data (G_OBJECT (editor), "rstto-editor-data");

    return d != NULL && d->modified;
}

static void
editor_data_free (EditorData *d)
{
    cairo_surface_destroy (d->image);
    cairo_surface_destroy (d->overlay);
    g_list_free_full (d->undo_stack, (GDestroyNotify) undo_entry_free);
    g_list_free_full (d->redo_stack, (GDestroyNotify) undo_entry_free);
    g_free (d);
}

/* ------------------------------------------------------------------ */
/* public                                                             */
/* ------------------------------------------------------------------ */

#define TOOLBAR_ICON_SIZE GTK_ICON_SIZE_SMALL_TOOLBAR

/* image from the first icon name the current theme provides */
static GtkWidget *
icon_image (const gchar * const *names)
{
    GIcon *icon = g_themed_icon_new_from_names ((gchar **) names, -1);
    GtkWidget *image = gtk_image_new_from_gicon (icon, TOOLBAR_ICON_SIZE);

    g_object_unref (icon);
    return image;
}

static GtkWidget *
make_icon_button (const gchar * const *names, const gchar *tooltip)
{
    GtkWidget *b = gtk_button_new ();

    gtk_container_add (GTK_CONTAINER (b), icon_image (names));
    gtk_widget_set_tooltip_text (b, tooltip);
    return b;
}

static GtkWidget *
make_tool_toggle (GtkWidget *group_member, const gchar * const *names, const gchar *tooltip)
{
    GtkWidget *b = (group_member == NULL)
        ? gtk_radio_button_new (NULL)
        : gtk_radio_button_new_from_widget (GTK_RADIO_BUTTON (group_member));

    gtk_toggle_button_set_mode (GTK_TOGGLE_BUTTON (b), FALSE);
    gtk_container_add (GTK_CONTAINER (b), icon_image (names));
    gtk_widget_set_tooltip_text (b, tooltip);
    return b;
}

GtkWidget *
rstto_editor_new (RsttoFile *file, RsttoEditorDoneFunc done, gpointer done_data)
{
    EditorData *d;
    GdkPixbuf *pixbuf, *oriented;
    GError *error = NULL;
    GtkWidget *bar, *sep, *btn;
    GdkRGBA red = { 1.0, 0.1, 0.1, 1.0 };
    cairo_t *cr;

    pixbuf = gdk_pixbuf_new_from_file (rstto_file_get_path (file), &error);
    if (pixbuf == NULL)
    {
        rstto_util_dialog_error (_("Could not open the image for editing"), error);
        g_clear_error (&error);
        return NULL;
    }
    oriented = gdk_pixbuf_apply_embedded_orientation (pixbuf);
    g_object_unref (pixbuf);
    pixbuf = oriented;

    d = g_new0 (EditorData, 1);
    d->file = file;
    d->done = done;
    d->done_data = done_data;
    d->image = cairo_image_surface_create (CAIRO_FORMAT_ARGB32,
                                           gdk_pixbuf_get_width (pixbuf),
                                           gdk_pixbuf_get_height (pixbuf));
    d->overlay = cairo_image_surface_create (CAIRO_FORMAT_ARGB32,
                                             gdk_pixbuf_get_width (pixbuf),
                                             gdk_pixbuf_get_height (pixbuf));
    cr = cairo_create (d->image);
    gdk_cairo_set_source_pixbuf (cr, pixbuf, 0, 0);
    cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint (cr);
    cairo_destroy (cr);
    g_object_unref (pixbuf);

    d->mode = MODE_DRAW;
    d->zoom = 0;

    d->root = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    g_object_set_data_full (G_OBJECT (d->root), "rstto-editor-data", d,
                            (GDestroyNotify) editor_data_free);

    /* ---- toolbar ---- */
    bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_container_set_border_width (GTK_CONTAINER (bar), 6);
    gtk_box_pack_start (GTK_BOX (d->root), bar, FALSE, FALSE, 0);

    {
        /* icon names from the system theme (first one found wins) */
        static const gchar * const icons_draw[]  = { "draw-brush", "tool-brush-symbolic", "document-edit-symbolic", NULL };
        static const gchar * const icons_erase[] = { "draw-eraser", "tool-eraser-symbolic", "edit-clear-symbolic", NULL };
        static const gchar * const icons_crop[]  = { "transform-crop", "tool-crop", "tool_crop", "image-crop",
                                                     "transform-crop-and-resize", "crop", "edit-cut-symbolic", NULL };
        static const gchar * const icons_apply[] = { "object-select-symbolic", "emblem-ok-symbolic", "dialog-ok-apply", NULL };
        static const gchar * const icons_undo[]  = { "edit-undo-symbolic", "edit-undo", NULL };
        static const gchar * const icons_redo[]  = { "edit-redo-symbolic", "edit-redo", NULL };
        static const gchar * const icons_fit[]   = { "zoom-fit-best-symbolic", "zoom-fit-best", NULL };
        static const gchar * const icons_100[]   = { "zoom-original-symbolic", "zoom-original", NULL };
        static const gchar * const icons_save[]  = { "document-save-symbolic", "document-save", NULL };
        static const gchar * const icons_saveas[] = { "document-save-as-symbolic", "document-save-as", NULL };

        /* ---- tools (left) ---- */
        d->draw_toggle = make_tool_toggle (NULL, icons_draw, _("Draw freehand on the image"));
        d->erase_toggle = make_tool_toggle (d->draw_toggle, icons_erase,
                                            _("Eraser: removes your strokes only, the image itself is not touched"));
        d->crop_toggle = make_tool_toggle (d->draw_toggle, icons_crop, _("Select an area to crop"));
        gtk_box_pack_start (GTK_BOX (bar), d->draw_toggle, FALSE, FALSE, 0);
        gtk_box_pack_start (GTK_BOX (bar), d->erase_toggle, FALSE, FALSE, 0);
        gtk_box_pack_start (GTK_BOX (bar), d->crop_toggle, FALSE, FALSE, 0);

        sep = gtk_separator_new (GTK_ORIENTATION_VERTICAL);
        gtk_box_pack_start (GTK_BOX (bar), sep, FALSE, FALSE, 4);

        /* colour picker (full chooser with custom colours / hex entry) */
        d->color_button = gtk_color_button_new_with_rgba (&red);
        gtk_color_chooser_set_use_alpha (GTK_COLOR_CHOOSER (d->color_button), TRUE);
        gtk_color_button_set_title (GTK_COLOR_BUTTON (d->color_button), _("Pick a colour"));
        gtk_widget_set_tooltip_text (d->color_button, _("Brush colour"));
        gtk_box_pack_start (GTK_BOX (bar), d->color_button, FALSE, FALSE, 0);

        d->pick_button = gtk_toggle_button_new ();
        gtk_button_set_image (GTK_BUTTON (d->pick_button),
                              gtk_image_new_from_icon_name ("color-select-symbolic", TOOLBAR_ICON_SIZE));
        gtk_widget_set_tooltip_text (d->pick_button, _("Pick a colour from the image, then click on it"));
        g_signal_connect (d->pick_button, "toggled", G_CALLBACK (cb_pick_toggled), d);
        gtk_box_pack_start (GTK_BOX (bar), d->pick_button, FALSE, FALSE, 0);

        d->size_spin = gtk_spin_button_new_with_range (1, 200, 1);
        gtk_spin_button_set_value (GTK_SPIN_BUTTON (d->size_spin), 4);
        gtk_widget_set_tooltip_text (d->size_spin, _("Brush / eraser size (px)"));
        gtk_box_pack_start (GTK_BOX (bar), d->size_spin, FALSE, FALSE, 0);

        d->apply_crop_button = make_icon_button (icons_apply,
                                                 _("Apply crop to the selection (Enter)"));
        gtk_box_pack_start (GTK_BOX (bar), d->apply_crop_button, FALSE, FALSE, 0);

        /* ---- right side, packed from the right edge: save as, save, redo, undo, 100%, fit ---- */
        btn = make_icon_button (icons_saveas, _("Save as a new file"));
        g_signal_connect (btn, "clicked", G_CALLBACK (cb_save_as), d);
        gtk_box_pack_end (GTK_BOX (bar), btn, FALSE, FALSE, 0);

        btn = make_icon_button (icons_save, _("Save: overwrite the original file (Ctrl+S)"));
        g_signal_connect (btn, "clicked", G_CALLBACK (cb_save), d);
        gtk_box_pack_end (GTK_BOX (bar), btn, FALSE, FALSE, 0);

        sep = gtk_separator_new (GTK_ORIENTATION_VERTICAL);
        gtk_box_pack_end (GTK_BOX (bar), sep, FALSE, FALSE, 4);

        d->redo_button = make_icon_button (icons_redo, _("Redo (Ctrl+Y)"));
        gtk_box_pack_end (GTK_BOX (bar), d->redo_button, FALSE, FALSE, 0);

        d->undo_button = make_icon_button (icons_undo, _("Undo (Ctrl+Z)"));
        gtk_box_pack_end (GTK_BOX (bar), d->undo_button, FALSE, FALSE, 0);

        sep = gtk_separator_new (GTK_ORIENTATION_VERTICAL);
        gtk_box_pack_end (GTK_BOX (bar), sep, FALSE, FALSE, 4);

        btn = make_icon_button (icons_100, _("Actual size (Ctrl+scroll to zoom, right/middle-drag to pan)"));
        g_signal_connect (btn, "clicked", G_CALLBACK (cb_zoom_100), d);
        gtk_box_pack_end (GTK_BOX (bar), btn, FALSE, FALSE, 0);

        btn = make_icon_button (icons_fit, _("Fit to window"));
        g_signal_connect (btn, "clicked", G_CALLBACK (cb_zoom_fit), d);
        gtk_box_pack_end (GTK_BOX (bar), btn, FALSE, FALSE, 0);
    }

    /* ---- canvas ---- */
    d->canvas = gtk_drawing_area_new ();
    gtk_widget_set_hexpand (d->canvas, TRUE);
    gtk_widget_set_vexpand (d->canvas, TRUE);
    gtk_widget_add_events (d->canvas, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK
                                      | GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK
                                      | GDK_LEAVE_NOTIFY_MASK);
    gtk_box_pack_start (GTK_BOX (d->root), d->canvas, TRUE, TRUE, 0);

    /* ---- status ---- */
    d->status_label = gtk_label_new ("");
    gtk_widget_set_halign (d->status_label, GTK_ALIGN_START);
    gtk_widget_set_margin_start (d->status_label, 8);
    gtk_widget_set_margin_top (d->status_label, 3);
    gtk_widget_set_margin_bottom (d->status_label, 3);
    gtk_box_pack_start (GTK_BOX (d->root), d->status_label, FALSE, FALSE, 0);

    g_signal_connect (d->draw_toggle, "toggled", G_CALLBACK (cb_mode_draw), d);
    g_signal_connect (d->erase_toggle, "toggled", G_CALLBACK (cb_mode_erase), d);
    g_signal_connect (d->crop_toggle, "toggled", G_CALLBACK (cb_mode_crop), d);
    g_signal_connect (d->apply_crop_button, "clicked", G_CALLBACK (cb_apply_crop), d);
    g_signal_connect (d->undo_button, "clicked", G_CALLBACK (cb_undo), d);
    g_signal_connect (d->redo_button, "clicked", G_CALLBACK (cb_redo), d);
    g_signal_connect (d->canvas, "draw", G_CALLBACK (cb_canvas_draw), d);
    g_signal_connect (d->canvas, "button-press-event", G_CALLBACK (cb_canvas_button_press), d);
    g_signal_connect (d->canvas, "button-release-event", G_CALLBACK (cb_canvas_button_release), d);
    g_signal_connect (d->canvas, "motion-notify-event", G_CALLBACK (cb_canvas_motion), d);
    g_signal_connect (d->canvas, "scroll-event", G_CALLBACK (cb_canvas_scroll), d);
    g_signal_connect (d->canvas, "leave-notify-event", G_CALLBACK (cb_canvas_leave), d);

    gtk_widget_show_all (d->root);
    update_ui (d);

    return d->root;
}
