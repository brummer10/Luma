
/*
 * Draw.ccc
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2024 brummer <brummer@web.de>
 */

/****************************************************************
        Draw.ccc - lixputty drawings for Luma LV2Host
                   
****************************************************************/

#include "xwidgets.h"


#ifdef __cplusplus
extern "C" {
#endif

static void roundrec(cairo_t *cr, float x, float y, float width, float height, float r) {
    cairo_arc(cr, x+r, y+r, r, M_PI, 3*M_PI/2);
    cairo_arc(cr, x+width-r, y+r, r, 3*M_PI/2, 0);
    cairo_arc(cr, x+width-r, y+height-r, r, 0, M_PI/2);
    cairo_arc(cr, x+r, y+height-r, r, M_PI/2, M_PI);
    cairo_close_path(cr);
}

// flat button
static void draw_button(void *w_, void* ) {
    Widget_t *w = (Widget_t*)w_;
    if (!w) return;
    Metrics_t metrics;
    os_get_window_metrics(w, &metrics);
    if (!metrics.visible) return;
    const int width = metrics.width;
    const int height = metrics.height;
    const bool toggled = adj_get_value(w->adj);
    const bool hover   = (w->state == 1);
    const bool pressed = (w->state == 2) || toggled;

    // base 0.145/0.153/0.169 is the color of the dock
    float f = 0.040f;                  // lift over the dock color
    if (hover)   f = 0.065f;
    if (pressed) f = -0.020f;

    roundrec(w->crb, 1.5, 1.5, width - 3, height - 3, 6.0);
    cairo_set_source_rgb(w->crb, 0.145f + f, 0.153f + f, 0.169f + f);
    cairo_fill_preserve(w->crb);
    const float b = hover ? 0.20f : 0.14f;   // border lift
    cairo_set_source_rgb(w->crb, 0.145f + b, 0.153f + b, 0.169f + b);
    cairo_set_line_width(w->crb, 1.0);
    cairo_stroke(w->crb);

    float offset = pressed ? 0.5 : 0.0;
    cairo_text_extents_t extents;
    cairo_text_extents(w->crb, "AXy", &extents);
    int hi = extents.height;
    use_text_color_scheme(w, get_color_state(w));
    cairo_set_font_size (w->crb, (w->app->normal_font+2)/w->scale.ascale);
    cairo_text_extents(w->crb, w->label, &extents);
    cairo_move_to (w->crb, (width-extents.width)*0.5 + offset, (height+hi)*0.5 + offset);
    cairo_text_path (w->crb, w->label);
    cairo_fill (w->crb);
}

static void draw_combobox_button(void *w_, void*) {
    Widget_t *w = (Widget_t*)w_;
    if (!w) return;
    Metrics_t metrics;
    os_get_window_metrics(w, &metrics);
    int width = metrics.width-4;
    int height = metrics.height-2;
    if (!metrics.visible) return;
    if (!w->state && (int)w->adj_y->value)
        w->state = 3;

    float offset = 0.0;
    if(w->state==1) {
        offset = 1.0;
    } else if(w->state==2) {
        offset = 2.0;
    } else if(w->state==3) {
        offset = 1.0;
    }
    use_text_color_scheme(w, get_color_state(w));

    float cx = width * 0.5f;
    float cy = height * 0.5f;
    float s = 5.0f;

    cairo_set_line_width(w->crb, 1.8);
    cairo_set_line_cap(w->crb, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(w->crb, CAIRO_LINE_JOIN_ROUND);

    cairo_move_to(w->crb, cx - s + offset, cy - 2.0f + offset);
    cairo_line_to(w->crb, cx + offset, cy + 2.5f + offset);
    cairo_line_to(w->crb, cx + s + offset, cy - 2.0f + offset);

    cairo_stroke(w->crb);
}


static void draw_combobox(void *w_, void*) {
    Widget_t *w = (Widget_t*)w_;
    if (!w) return;
    Metrics_t metrics;
    os_get_window_metrics(w, &metrics);
    int width = metrics.width-4;
    int height = metrics.height-4;
    if (!metrics.visible) return;
    int v = (int)adj_get_value(w->adj);
    int vl = v - (int) w->adj->min_value;
   // if (v<0) return;
    Widget_t * menu = w->childlist->childs[1];
    Widget_t* view_port =  menu->childlist->childs[0];
    ComboBox_t *comboboxlist = (ComboBox_t*)view_port->parent_struct;
   // cairo_set_source_rgba(w->crb, UI_FRAME);
   // cairo_paint(w->crb);

    roundrec(w->crb,2.0, 2.0, width, height, 6);
    cairo_set_line_width(w->crb, 1.0);

    if(w->state==0) {
        use_shadow_color_scheme(w, NORMAL_);
        cairo_fill_preserve(w->crb);
    } else if(w->state==1) {
        use_shadow_color_scheme(w, PRELIGHT_);
        cairo_fill_preserve(w->crb);
        cairo_set_line_width(w->crb, 1.5);
    } else if(w->state==2) {
        use_shadow_color_scheme(w, SELECTED_);
        cairo_fill_preserve(w->crb);
    } else if(w->state==3) {
        use_shadow_color_scheme(w, ACTIVE_);
        cairo_fill_preserve(w->crb);
    } else if(w->state==4) {
        use_shadow_color_scheme(w, INSENSITIVE_);
        cairo_fill_preserve(w->crb);
    }
    //setFrameColour(w, w->crb,2.0, 2.0, width, height);
    const float b = (w->state==2) ? 0.20f : 0.14f;   // border lift
    cairo_set_source_rgb(w->crb, 0.145f + b, 0.153f + b, 0.169f + b);
    cairo_stroke(w->crb);

    if (comboboxlist->list_size<1) return;
    if (vl<0) return;

    cairo_text_extents_t extents;

    use_text_color_scheme(w, get_color_state(w));
    float font_size = w->app->normal_font/comboboxlist->sc;
    cairo_set_font_size (w->crb, font_size);
    cairo_text_extents(w->crb,"Ay", &extents);
    double h = extents.height;

    cairo_move_to (w->crb, 15, (height+h)*0.55);
    cairo_text_path (w->crb, comboboxlist->list_names[vl]);
    cairo_fill (w->crb);
    cairo_new_path (w->crb);
}

#ifdef __cplusplus
}
#endif
