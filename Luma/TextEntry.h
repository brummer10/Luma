
/*
 * TextEntry.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2024 brummer <brummer@web.de>
 */

/****************************************************************
        TextEntry - generate a text entry window 
                    and forward the input to the caller
****************************************************************/

#pragma once

#include "xwidgets.h"

#ifndef TEXTENTRY_H
#define TEXTENTRY_H

class TextEntry
{
public:

/****************************************************************
                Create and show a text entry widget
****************************************************************/

    Widget_t *addTextEntry(Widget_t *parent, const char * ,
                                    int x, int y, int width, int height) {
        Widget_t *textentry = create_widget(parent->app, parent, x, y, width, height);
        memset(textentry->input_label, 0, 32 * (sizeof textentry->input_label[0]) );
        textentry->func.expose_callback = entry_add_text;
        textentry->func.key_press_callback = entry_get_text;
        //textentry->flags &= ~USE_TRANSPARENCY;
        textentry->scale.gravity = CENTER;
        textentry->parent = parent;
        widget_show_all(textentry);
        return textentry;
    }

private:

/****************************************************************
            Okay button callback forward input to caller
            and destroy the window
****************************************************************/

    static void message_okay_callback(void *w_, void* ) {
        Widget_t *wid = (Widget_t*)w_;
        if (wid->flags & HAS_POINTER && !adj_get_value(wid->adj)){
            Widget_t *p = (Widget_t*)wid->parent;
            Widget_t *textentry = p->childlist->childs[0];
            Widget_t *pp = (Widget_t*)p->parent;
            if (strlen( textentry->input_label)) {
                textentry->input_label[strlen( textentry->input_label)-1] = 0;
                textentry->label = textentry->input_label;
                pp->func.dialog_callback(pp,&textentry->label);
            }
            destroy_widget(p, p->app);
        }
    }

/****************************************************************
                Text input handling
****************************************************************/

    static void entry_add_text(void  *w_, void *label_) {
        Widget_t *w = (Widget_t*)w_;
        if (!w) return;
        char *label = (char*)label_;
        if (!label) {
            label = (char*)"";
        }
        draw_entry(w,NULL);
        cairo_text_extents_t extents;
        use_text_color_scheme(w, NORMAL_);
        cairo_set_font_size (w->crb, 14.0);
        if (strlen( w->input_label))
             w->input_label[strlen( w->input_label)-1] = 0;
        if (strlen( w->input_label)<30) {
            if (strlen(label))
            strcat( w->input_label, label);
        }
        w->label = w->input_label;
        strcat( w->input_label, "|");
        cairo_set_font_size (w->crb, 15.0);
        cairo_text_extents(w->crb, "AOy" , &extents);

        cairo_move_to (w->crb, 4, 3.0+extents.height);
        cairo_text_path (w->crb, w->input_label);
        cairo_fill (w->crb);
    }

    static void entry_clip(Widget_t *w) {
        draw_entry(w,NULL);
        cairo_text_extents_t extents;
        use_text_color_scheme(w, NORMAL_);
        cairo_set_font_size (w->crb, 14.0);

        // check for UTF 8 char
        if (strlen( w->input_label)>=2) {
            int i = strlen( w->input_label)-1;
            int j = 0;
            int u = 0;
            for(;i>0;i--) {
                if(IS_UTF8(w->input_label[i])) {
                     u++;
                }
                j++;
                if (u == 1) break;
                if (j>2) break;
            }
            if (!u) j =2;

            memset(&w->input_label[strlen( w->input_label)-(sizeof(char)*(j))],0,sizeof(char)*(j));
            strcat( w->input_label, "|");
        }
        cairo_set_font_size (w->crb, 15.0);
        cairo_text_extents(w->crb, "AOy" , &extents);

        cairo_move_to (w->crb, 4, 3.0+extents.height);
        cairo_text_path (w->crb, w->input_label);
        cairo_fill (w->crb);
    }

    static void entry_get_text(void *w_, void *key_, void *) {
        Widget_t *w = (Widget_t*)w_;
        if (!w) return;
        XKeyEvent *key = (XKeyEvent*)key_;
        if (!key) return;
        int nk = key_mapping(w->app->dpy, key);
        if (nk == 11) {
            entry_clip(w);
        } else {
            char buf[32];
            memset(buf, 0, 32);
            bool status = os_get_keyboard_input(w, key, buf, sizeof(buf) - 1);
            if(status){
                entry_add_text(w, buf);
            }
        }
        os_expose_widget(w);
        w->func.value_changed_callback(w,nullptr);
    }

/****************************************************************
                        Drawings
****************************************************************/

    static void roundrec(cairo_t *cr, float x, float y, float width, float height, float r) {
        cairo_arc(cr, x+r, y+r, r, M_PI, 3*M_PI/2);
        cairo_arc(cr, x+width-r, y+r, r, 3*M_PI/2, 0);
        cairo_arc(cr, x+width-r, y+height-r, r, 0, M_PI/2);
        cairo_arc(cr, x+r, y+height-r, r, M_PI/2, M_PI);
        cairo_close_path(cr);
    }

    static void setFrameColour(Widget_t* w, int x, int y, int , int h) {
        Colors *c = get_color_scheme(w, NORMAL_);
        cairo_pattern_t *pat = cairo_pattern_create_linear (x, y, x, y + h);
        cairo_pattern_add_color_stop_rgba
            (pat, 1, c->bg[0]*1.9, c->bg[1]*1.9, c->bg[2]*1.9,1.0);
        cairo_pattern_add_color_stop_rgba
            (pat, 0, c->bg[0]*0.2, c->bg[1]*0.2, c->bg[2]*0.2,1.0);
        cairo_set_source(w->crb, pat);
        cairo_pattern_destroy (pat);
    }

    static void draw_entry(void *w_, void* ) {
        Widget_t *w = (Widget_t*)w_;
        if (!w) return;
        Metrics_t metrics;
        os_get_window_metrics(w, &metrics);
        int width = metrics.width;
        int height = metrics.height;
        if (!metrics.visible) return;

        use_base_color_scheme(w, NORMAL_);
        roundrec(w->crb,1,1,width-2,height-2, 8);
        cairo_fill_preserve (w->crb);
        setFrameColour(w,0,0,width,height);
        cairo_set_line_width(w->crb, 2.0);
        cairo_stroke(w->crb);

        use_text_color_scheme(w, NORMAL_);
        cairo_set_font_size (w->crb, 9.0);

        cairo_move_to (w->crb, 4, 9);
        cairo_text_path (w->crb, " ");
        cairo_fill (w->crb);
    }

};

#endif
