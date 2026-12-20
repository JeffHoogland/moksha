#include <e.h>
#include <Eina.h>
#include <Ecore.h>
#include "lib/common.h"
#include "lib/epulse.h"
#include "e_mod_main.h"

//~ #define VOLUME_STEP (PA_VOLUME_NORM / BASE_VOLUME_STEP)
#define VOLUME_STEP (PA_VOLUME_NORM / 100 * 5) // volume step set up to 5%

/* module requirements */
EAPI E_Module_Api e_modapi =
   {
      E_MODULE_API_VERSION,
      "Pulse Mixer"
   };

/* necessary forward declaration */
static E_Gadcon_Client *_gc_init(E_Gadcon *gc, const char *name,
                                 const char *id, const char *style);
static void             _gc_shutdown(E_Gadcon_Client *gcc);
static void             _gc_orient(E_Gadcon_Client *gcc,
                                   E_Gadcon_Orient orient EINA_UNUSED);
static const char      *_gc_label(const E_Gadcon_Client_Class *client_class);
static Evas_Object     *_gc_icon(const E_Gadcon_Client_Class *client_class,
                                 Evas *evas);
static const char      *_gc_id_new(const E_Gadcon_Client_Class *client_class);
static                 E_Module *epulse_module = NULL;


static const E_Gadcon_Client_Class _gadcon_class =
   {
      GADCON_CLIENT_CLASS_VERSION,
      "pulse_mixer",
      {
         _gc_init, _gc_shutdown,
         _gc_orient, _gc_label, _gc_icon, _gc_id_new, NULL,
         e_gadcon_site_is_not_toolbar
      },
      E_GADCON_CLIENT_STYLE_PLAIN
   };

typedef struct _Sink Sink;
struct _Sink {
   int index;
   pa_cvolume volume;
   int mute;
   char *name;
};

typedef struct _App App;
struct _App {
   int index;
   pa_cvolume volume;
   int mute;
   char *name;
   double added_at;
};

/* last volume/mute the user chose for an application (by name) */
typedef struct _App_Saved App_Saved;
struct _App_Saved {
   pa_volume_t vol;
   int mute;
};

typedef struct _Instance Instance;

/* one row of the per-application list in the popup */
typedef struct _App_Row App_Row;
struct _App_Row {
   Instance *inst;
   int index;          /* sink input index */
   int val;            /* slider value */
   int mute;           /* check value */
   Eina_Bool updating; /* ignore widget callbacks while we set values */
   Evas_Object *label;
   Evas_Object *slider;
   Evas_Object *check;
};

typedef struct _Context Context;
struct _Context
{
   char *theme;
   Ecore_Exe *epulse;
   Ecore_Event_Handler *disconnected_handler;
   Ecore_Event_Handler *epulse_event_handler;
   Ecore_Event_Handler *sink_default_handler;
   Ecore_Event_Handler *sink_changed_handler;
   Ecore_Event_Handler *sink_added_handler;
   Ecore_Event_Handler *sink_removed_handler;
   Ecore_Event_Handler *app_added_handler;
   Ecore_Event_Handler *app_changed_handler;
   Ecore_Event_Handler *app_removed_handler;
   Sink *sink_default;
   E_Module *module;
   Eina_List *instances;
   Eina_List *sinks;
   Eina_List *apps;
   Eina_Hash *saved;
   E_Menu *menu;
   unsigned int notification_id;

   struct {
      E_Action *incr;
      E_Action *decr;
      E_Action *mute;
   } actions;
};

struct _Instance
{
   E_Gadcon_Client *gcc;

   E_Gadcon_Popup *popup;
   Evas_Object *gadget;
   Evas_Object *list;
   Evas_Object *slider;
   Evas_Object *check;

   int mute;
   int master_val;
   Eina_List *rows;
   Ecore_Job *rebuild_job;
   int apps_first;
   Evas_Object *apps_info;

    struct
   {
      Ecore_X_Window win;
      Ecore_Event_Handler *mouse_up;
      Ecore_Event_Handler *key_down;
      Ecore_Event_Handler *wheel;
   } input;

};

static int _notification_id = 0;

static void     _mixer_popup_input_window_create(Instance *inst);
static void     _mixer_popup_input_window_destroy(Instance *inst);
static void     _popup_del(Instance *inst);
static void     _notify_cb(void *data EINA_UNUSED, unsigned int id);
static void     _popup_new(Instance *inst);

static Context  *mixer_context = NULL;

static void
_notify_cb(void *data EINA_UNUSED, unsigned int id)
{
   _notification_id = id;
}

static void
_notify(const int val)
{
   if (val < 0)
     return;

   //E_Mixer_Module_Context *ctxt;
   char *icon, buf[56];
   int ret;
   E_Notification_Notify n;
   memset(&n, 0, sizeof(E_Notification_Notify));

   ret = snprintf(buf, (sizeof(buf) - 1), "%s: %d%%", _("New volume"), val);
   if ((ret < 0) || ((unsigned int)ret > sizeof(buf)))
     return;
   //Names are taken from FDO icon naming scheme
   if (val == 0)
     icon = "audio-volume-muted";
   else if ((val > 33) && (val < 66))
     icon = "audio-volume-medium";
   else if (val < 34)
     icon = "audio-volume-low";
   else if (val < 153)
     icon = "audio-volume-high";
   else
   {
     icon = "dialog-warning";
     snprintf(buf, sizeof(buf), "%s", _("Volume limit reached!"));
   }
   n.app_name = _("EPulse");
   n.replaces_id = _notification_id;
   n.icon.icon = icon;
   n.summary = _("Volume changed");
   n.body = buf;
   //n.timeout = 2000;
   e_notification_client_send(&n, _notify_cb, NULL);
}

static void
_mixer_popup_update(Instance *inst, int mute, int vol)
{
   e_widget_check_checked_set(inst->check, mute);
   e_slider_value_set(inst->slider, vol);
}

static void
_mixer_gadget_update(void)
{
   Edje_Message_Int_Set *msg;
   Instance *inst;
   Eina_List*l;

   EINA_LIST_FOREACH(mixer_context->instances, l, inst)
     {
        msg = alloca(sizeof(Edje_Message_Int_Set) + (2 * sizeof(int)));
        msg->count = 3;

        if (!mixer_context->sink_default)
          {
             msg->val[0] = EINA_FALSE;
             msg->val[1] = 0;
             msg->val[2] = 0;
             if (inst->popup)
               _popup_del(inst);
          }
        else
          {
             pa_volume_t vol =
                pa_cvolume_avg(&mixer_context->sink_default->volume);
             msg->val[0] = mixer_context->sink_default->mute;
             msg->val[1] = PA_VOLUME_TO_INT(vol);
             msg->val[2] = msg->val[1];
             if (inst->popup)
               _mixer_popup_update(inst, mixer_context->sink_default->mute,
                                    msg->val[1]);
          }
        edje_object_message_send(inst->gadget, EDJE_MESSAGE_INT_SET, 0, msg);
        edje_object_signal_emit(inst->gadget, "e,action,volume,change", "e");
     }
}

static void
_volume_increase_cb(E_Object *obj EINA_UNUSED, const char *params EINA_UNUSED)
{
   EINA_SAFETY_ON_NULL_RETURN(mixer_context->sink_default);

   Sink *s = mixer_context->sink_default;
   pa_cvolume v = s->volume;

   //volume max limit
   if (PA_VOLUME_TO_INT(pa_cvolume_avg(&mixer_context->sink_default->volume)) < 153)
   {
     pa_cvolume_inc(&v, VOLUME_STEP);
     epulse_sink_volume_set(s->index, v);
   }
   else
    _notify(153);
}

static void
_volume_decrease_cb(E_Object *obj EINA_UNUSED, const char *params EINA_UNUSED)
{
   EINA_SAFETY_ON_NULL_RETURN(mixer_context->sink_default);

   Sink *s = mixer_context->sink_default;
   pa_cvolume v = s->volume;
   pa_cvolume_dec(&v, VOLUME_STEP);

   epulse_sink_volume_set(s->index, v);
   if (PA_VOLUME_TO_INT(pa_cvolume_avg(&mixer_context->sink_default->volume)) == 0)
     _notify(0);
}

static void
_volume_mute_cb(E_Object *obj EINA_UNUSED, const char *params EINA_UNUSED)
{
   EINA_SAFETY_ON_NULL_RETURN(mixer_context->sink_default);

   Sink *s = mixer_context->sink_default;
   int mute = !s->mute;
   if (!epulse_sink_mute_set(s->index, mute))
     {
        WRN("Could not mute the sink: %d", s->index);
        return;
     }
}

static void
_actions_register(void)
{
   mixer_context->actions.incr = e_action_add("volume_increase");
   if (mixer_context->actions.incr)
     {
        mixer_context->actions.incr->func.go = _volume_increase_cb;
        e_action_predef_name_set("Mixer", _("Increase Volume"),
                                 "volume_increase", NULL, NULL, 0);
     }

   mixer_context->actions.decr = e_action_add("volume_decrease");
   if (mixer_context->actions.decr)
     {
        mixer_context->actions.decr->func.go = _volume_decrease_cb;
        e_action_predef_name_set("Mixer", _("Decrease Volume"),
                                 "volume_decrease", NULL, NULL, 0);
     }

   mixer_context->actions.mute = e_action_add("volume_mute");
   if (mixer_context->actions.mute)
     {
        mixer_context->actions.mute->func.go = _volume_mute_cb;
        e_action_predef_name_set("Mixer", _("Mute volume"), "volume_mute",
                                 NULL, NULL, 0);
     }

   e_managers_keys_ungrab();
   e_managers_keys_grab();
}

static void
_actions_unregister(void)
{
   if (mixer_context->actions.incr)
     {
        e_action_predef_name_del("Mixer", _("Volume Increase"));
        e_action_del("volume_increase");
        mixer_context->actions.incr = NULL;
     }

   if (mixer_context->actions.decr)
     {
        e_action_predef_name_del("Mixer", _("Volume Mute"));
        e_action_del("volume_decrease");
        mixer_context->actions.decr = NULL;
     }

   if (mixer_context->actions.mute)
     {
        e_action_predef_name_del("Mixer", _("Volume Mute"));
        e_action_del("volume_mute");
        mixer_context->actions.mute = NULL;
     }

   e_managers_keys_ungrab();
   e_managers_keys_grab();
}

static App *
_app_find(int index)
{
   Eina_List *l;
   App *a;

   EINA_LIST_FOREACH(mixer_context->apps, l, a)
     if (a->index == index) return a;
   return NULL;
}

static void
_app_free(App *a)
{
   free(a->name);
   free(a);
}

static void
_app_save(App *a)
{
   App_Saved *sv;

   if (!a->name || !*a->name) return;
   if (!mixer_context->saved)
     mixer_context->saved = eina_hash_string_superfast_new(free);
   sv = eina_hash_find(mixer_context->saved, a->name);
   if (!sv)
     {
        sv = calloc(1, sizeof(App_Saved));
        if (!sv) return;
        eina_hash_add(mixer_context->saved, a->name, sv);
     }
   sv->vol = pa_cvolume_avg(&a->volume);
   sv->mute = a->mute;
}

/* re-apply what the user chose before (e.g. a browser recreated its stream) */
static void
_app_restore(App *a)
{
   App_Saved *sv;

   if (!mixer_context->saved || !a->name) return;
   sv = eina_hash_find(mixer_context->saved, a->name);
   if (!sv) return;

   if (pa_cvolume_avg(&a->volume) != sv->vol)
     {
        pa_cvolume_set(&a->volume, a->volume.channels, sv->vol);
        epulse_sink_input_volume_set(a->index, a->volume);
     }
   if (a->mute != sv->mute)
     {
        a->mute = sv->mute;
        epulse_sink_input_mute_set(a->index, sv->mute);
     }
}

static void
_app_rows_free(Instance *inst)
{
   App_Row *r;

   EINA_LIST_FREE(inst->rows, r)
     free(r);
}

static void
_app_row_update(App_Row *r, App *a)
{
   r->updating = EINA_TRUE;
   r->val = PA_VOLUME_TO_INT(pa_cvolume_avg(&a->volume));
   r->mute = a->mute;
   e_widget_slider_value_int_set(r->slider, r->val);
   e_widget_check_checked_set(r->check, r->mute);
   r->updating = EINA_FALSE;
}

static void
_app_slider_changed_cb(void *data, Evas_Object *obj)
{
   App_Row *r = data;
   App *a = _app_find(r->index);
   int val;

   if (!a || r->updating) return;

   e_widget_slider_value_int_get(obj, &val);
   pa_cvolume_set(&a->volume, a->volume.channels, INT_TO_PA_VOLUME(val));
   epulse_sink_input_volume_set(a->index, a->volume);
   _app_save(a);
}

static void
_app_check_changed_cb(void *data, Evas_Object *obj,
                      void *event EINA_UNUSED)
{
   App_Row *r = data;
   App *a = _app_find(r->index);
   int mute;

   if (!a || r->updating) return;

   mute = !!e_widget_check_checked_get(obj);
   if (!epulse_sink_input_mute_set(a->index, mute))
     {
        WRN("Could not mute the sink input: %d", a->index);
        return;
     }
   a->mute = mute;
   _app_save(a);
}

#define APPS_VISIBLE 3

static App *
_app_nth(int n)
{
   return eina_list_nth(mixer_context->apps, n);
}

static void
_apps_info_update(Instance *inst)
{
   char buf[64];
   int n = eina_list_count(mixer_context->apps);
   int last = inst->apps_first + APPS_VISIBLE;

   if (!inst->apps_info) return;
   if (last > n) last = n;
   snprintf(buf, sizeof(buf), "%d-%d / %d", inst->apps_first + 1, last, n);
   e_widget_label_text_set(inst->apps_info, buf);
}

/* point the (fixed number of) rows at the apps starting at apps_first */
static void
_apps_rows_refresh(Instance *inst)
{
   Eina_List *l;
   App_Row *r;
   int i = 0;

   EINA_LIST_FOREACH(inst->rows, l, r)
     {
        App *a = _app_nth(inst->apps_first + i++);
        if (!a) continue;
        r->index = a->index;
        e_widget_label_text_set(r->label, a->name);
        _app_row_update(r, a);
     }
   _apps_info_update(inst);
}

static void
_apps_wheel_cb(void *data, Evas *evas EINA_UNUSED, Evas_Object *obj EINA_UNUSED,
               void *event)
{
   Instance *inst = data;
   Evas_Event_Mouse_Wheel *ev = event;
   int n = eina_list_count(mixer_context->apps);
   int first = inst->apps_first;

   if (n <= APPS_VISIBLE) return;

   first += (ev->z > 0) ? 1 : -1;
   if (first > n - APPS_VISIBLE) first = n - APPS_VISIBLE;
   if (first < 0) first = 0;

   ev->event_flags |= EVAS_EVENT_FLAG_ON_HOLD;
   if (first == inst->apps_first) return;
   inst->apps_first = first;
   _apps_rows_refresh(inst);
}

static void
_apps_wheel_hook(Instance *inst, Evas_Object *o)
{
   evas_object_event_callback_priority_add(o, EVAS_CALLBACK_MOUSE_WHEEL,
                                           EVAS_CALLBACK_PRIORITY_BEFORE,
                                           _apps_wheel_cb, inst);
}

/* Builds "application name / mute / volume slider" rows, APPS_VISIBLE at a
 * time; the mouse wheel moves the window when there are more apps */
static Evas_Object *
_popup_apps_new(Instance *inst, Evas *evas)
{
   Evas_Object *box, *table,  *frame;
   Evas_Coord mw, mh;
   int n = eina_list_count(mixer_context->apps);
   int i, shown, row = 0;

   inst->apps_info = NULL;
   if (n == 0)
     return e_widget_label_add(evas, _("No applications playing"));

   if (inst->apps_first > n - APPS_VISIBLE) inst->apps_first = n - APPS_VISIBLE;
   if (inst->apps_first < 0) inst->apps_first = 0;

   shown = (n < APPS_VISIBLE) ? n : APPS_VISIBLE;
   box = e_widget_list_add(evas, 0, 0);
   table = e_widget_table_add(evas, 0);

   for (i = 0; i < shown; i++)
     {
        App *a = _app_nth(inst->apps_first + i);
        App_Row *r = E_NEW(App_Row, 1);

        if (!r || !a) { free(r); continue; }

        r->inst = inst;
        r->index = a->index;
        r->val = PA_VOLUME_TO_INT(pa_cvolume_avg(&a->volume));
        r->mute = a->mute;
        inst->rows = eina_list_append(inst->rows, r);

        r->label = e_widget_label_add(evas, a->name);
        _apps_wheel_hook(inst, r->label);
        e_widget_table_object_append(table, r->label, 0, row++, 2, 1,
                                     1, 0, 1, 0);

        r->check = e_widget_check_add(evas, _("Mute"), &r->mute);
        evas_object_smart_callback_add(r->check, "changed",
                                       _app_check_changed_cb, r);
        _apps_wheel_hook(inst, r->check);
        e_widget_table_object_append(table, r->check, 0, row, 1, 1,
                                     0, 0, 0, 0);

        r->slider = e_widget_slider_add(evas, 1, 0, "%2.0f", 0, 153, 1.0, 0,
                                        NULL, &r->val, 90);
        e_widget_on_change_hook_set(r->slider, _app_slider_changed_cb, r);
        e_widget_table_object_append(table, r->slider, 1, row++, 1, 1,
                                     1, 0, 1, 0);
     }
   _apps_wheel_hook(inst, table);

   /* the scrollframe only provides the frame look: the 3 rows always fit */
   e_widget_size_min_get(table, &mw, &mh);
   frame = e_widget_scrollframe_simple_add(evas, table);
   e_widget_size_min_set(frame, mw + 8, mh + 8);

   e_widget_list_object_append(box, frame, 1, 1, 0.5);

   if (n > APPS_VISIBLE)
     {
        inst->apps_info = e_widget_label_add(evas, "");
        _apps_wheel_hook(inst, inst->apps_info);
        e_widget_list_object_append(box, inst->apps_info, 1, 0, 0.5);
        _apps_info_update(inst);
     }

   return box;
}

static void
_apps_rebuild_job_cb(void *data)
{
   Instance *inst = data;

   inst->rebuild_job = NULL;
   if (!inst->popup) return;
   _popup_del(inst);
   _popup_new(inst);
}

static void
_apps_rebuild_schedule(Instance *inst)
{
   if (inst->popup && !inst->rebuild_job)
     inst->rebuild_job = ecore_job_add(_apps_rebuild_job_cb, inst);
}

/* app list changed (added/removed): rebuild open popups */
static void
_apps_structure_changed(void)
{
   Instance *inst;
   Eina_List *l;

   EINA_LIST_FOREACH(mixer_context->instances, l, inst)
     _apps_rebuild_schedule(inst);
}

static void
_popup_del(Instance *inst)
{
   if (!inst->popup) return;
   if (inst->popup)
     {
       inst->slider = NULL;
       inst->check = NULL;
       inst->list = NULL;
       inst->apps_info = NULL;
       _app_rows_free(inst);

       _mixer_popup_input_window_destroy(inst);
       e_object_del(E_OBJECT(inst->popup));
       inst->popup = NULL;
     }
}

static void
_popup_del_cb(void *obj)
{
   _popup_del(e_object_data_get(obj));
}

static Eina_Bool
_epulse_del_cb(void *data EINA_UNUSED, int type EINA_UNUSED,
               void *info EINA_UNUSED)
{
   mixer_context->epulse = NULL;
   if (mixer_context->epulse_event_handler)
      ecore_event_handler_del(mixer_context->epulse_event_handler);
   mixer_context->epulse_event_handler = NULL;

   return EINA_TRUE;
}

static void
_epulse_exec_cb(void *data, void *data2 EINA_UNUSED)
{
   Instance *inst = data;

   _popup_del(inst);
   _mixer_popup_input_window_destroy(inst);
   if (mixer_context->epulse)
      return;

   mixer_context->epulse = e_util_exe_safe_run("pavucontrol", NULL);
   if (mixer_context->epulse_event_handler)
      ecore_event_handler_del(mixer_context->epulse_event_handler);
   mixer_context->epulse_event_handler =
      ecore_event_handler_add(ECORE_EXE_EVENT_DEL, _epulse_del_cb, NULL);
}

static void
_check_changed_cb(void *data EINA_UNUSED, Evas_Object *obj EINA_UNUSED,
                  void *event EINA_UNUSED)
{
   Sink *s = mixer_context->sink_default;
   s->mute = !s->mute;
   if (!epulse_sink_mute_set(s->index, s->mute))
     {
        WRN("Could not mute the sink: %d", s->index);
        s->mute = !s->mute;
        return;
     }

   _mixer_gadget_update();
}

static void
_slider_changed_cb(void *data EINA_UNUSED, Evas_Object *obj)
{
   EINA_SAFETY_ON_NULL_RETURN(obj);
   int val;
   pa_volume_t v;
   Sink *s = mixer_context->sink_default;

   e_widget_slider_value_int_get(obj, &val);
   v = INT_TO_PA_VOLUME(val);

   pa_cvolume_set(&s->volume, s->volume.channels, v);
   epulse_sink_volume_set(s->index, s->volume);
}

static Evas_Object *
_popup_add_slider(Instance *inst)
{
   pa_volume_t vol = pa_cvolume_avg(&mixer_context->sink_default->volume);
   inst->master_val = PA_VOLUME_TO_INT(vol);

   Evas_Object *slider = e_widget_slider_add(inst->popup->win->evas, 1, 0, "%2.0f", 0, 153, 1.0, 0, NULL, &inst->master_val, 40);
   //evas_object_smart_callback_add(slider, "changed", _slider_changed_cb,  NULL);
   e_widget_on_change_hook_set(slider, _slider_changed_cb, NULL);

   
   return slider;
}

static void
_sink_selected_cb(void *data)
{
   Sink *s = data;

   mixer_context->sink_default = s;
   _mixer_gadget_update();
}

static void
_popup_new(Instance *inst)
{
   Evas_Object *button, *list;
   Evas *evas;
   Evas_Coord mw, mh;
   Sink *s;
   Eina_List *l;
   int pos = 0;

   EINA_SAFETY_ON_NULL_RETURN(mixer_context->sink_default);

   inst->popup = e_gadcon_popup_new(inst->gcc);
   evas = inst->popup->win->evas;

   list = e_widget_list_add(evas, 0, 0);

   inst->list = e_widget_ilist_add(evas, 24, 24, NULL);
   e_widget_size_min_set(inst->list, 120, 100);
   e_widget_list_object_append(list, inst->list, 1, 1, 0.5);

   EINA_LIST_FOREACH(mixer_context->sinks, l, s)
     {
        e_widget_ilist_append_full(inst->list, NULL, NULL, s->name,
                                   _sink_selected_cb,
                                   s, NULL);
        if (mixer_context->sink_default == s)
           e_widget_ilist_selected_set(inst->list, pos);

        pos++;
     }

   inst->slider = _popup_add_slider(inst);
   e_widget_list_object_append(list, inst->slider, 1, 1, 0.5);

   inst->mute = mixer_context->sink_default->mute;
   inst->check = e_widget_check_add(evas, _("Mute"),
                                    &inst->mute);
   e_widget_list_object_append(list, inst->check, 1, 0, 0.5);
   evas_object_smart_callback_add(inst->check, "changed", _check_changed_cb,
                                  NULL);

   e_widget_list_object_append(list, _popup_apps_new(inst, evas), 1, 1, 0.5);

   button = e_widget_button_add(evas, NULL, "preferences-system",
                                _epulse_exec_cb, inst, NULL);
   e_widget_list_object_append(list, button, 1, 0, 0.5);

   e_widget_size_min_get(list, &mw, &mh);
   if (mh < 208) mh = 208;
   if (mw < 275) mw = 275;
   e_widget_size_min_set(list, mw, mh);

   e_gadcon_popup_content_set(inst->popup, list);

   e_gadcon_popup_show(inst->popup);
   e_object_data_set(E_OBJECT(inst->popup), inst);
   E_OBJECT_DEL_SET(inst->popup, _popup_del_cb);
   _mixer_popup_input_window_create(inst);
}

static void
_menu_cb(void *data, E_Menu *menu EINA_UNUSED, E_Menu_Item *mi EINA_UNUSED)
{
   _epulse_exec_cb(data, NULL);
}

static void
_menu_new(Instance *inst, Evas_Event_Mouse_Down *ev)
{
   E_Zone *zone;
   E_Menu *m;
   E_Menu_Item *mi;
   int x, y;


   zone = e_util_zone_current_get(e_manager_current_get());

   m = e_menu_new();

   mi = e_menu_item_new(m);
   e_menu_item_label_set(mi, _("Advanced"));
   e_util_menu_item_theme_icon_set(mi, "configure");
   e_menu_item_callback_set(mi, _menu_cb, inst);

   m = e_gadcon_client_util_menu_items_append(inst->gcc, m, 0);
   e_gadcon_canvas_zone_geometry_get(inst->gcc->gadcon, &x, &y, NULL, NULL);
   e_menu_activate_mouse(m, zone, x + ev->output.x, y + ev->output.y,
                         1, 1, E_MENU_POP_DIRECTION_AUTO, ev->timestamp);
   evas_event_feed_mouse_up(inst->gcc->gadcon->evas, ev->button,
                            EVAS_BUTTON_NONE, ev->timestamp, NULL);
}

static void
_mouse_down_cb(void *data, Evas *evas EINA_UNUSED,
               Evas_Object *obj EINA_UNUSED, void *event)
{
   Instance *inst = data;
   Evas_Event_Mouse_Down *ev = event;

   if (ev->button == 1)
     {
        if (!inst->popup)
          {
             inst->apps_first = 0;
             _popup_new(inst);
          }
     }
   else if (ev->button == 2)
     {
        _volume_mute_cb(NULL, NULL);
     }
   else if (ev->button == 3)
     {
        _menu_new(inst, ev);
     }
}

static void
_mouse_wheel_cb(void *data EINA_UNUSED, Evas *evas EINA_UNUSED,
                Evas_Object *obj EINA_UNUSED, void *event)
{
   Evas_Event_Mouse_Wheel *ev = event;

   if (ev->z > 0)
     _volume_decrease_cb(NULL, NULL);
   else if (ev->z < 0)
     _volume_increase_cb(NULL, NULL);
}

/*
 * Gadcon functions
 */
static E_Gadcon_Client *
_gc_init(E_Gadcon *gc, const char *name, const char *id, const char *style)
{
   E_Gadcon_Client *gcc;
   Instance *inst;

   inst = E_NEW(Instance, 1);

   inst->gadget = edje_object_add(gc->evas);
   /*edje_object_file_set(inst->gadget, mixer_context->theme,
                        "e/modules/mixer/main");*/
   e_theme_edje_object_set(inst->gadget, "base/theme/modules/mixer",
                           "e/modules/mixer/main");

   gcc = e_gadcon_client_new(gc, name, id, style, inst->gadget);
   gcc->data = inst;
   inst->gcc = gcc;

   evas_object_event_callback_add(inst->gadget, EVAS_CALLBACK_MOUSE_DOWN,
                                  _mouse_down_cb, inst);
   evas_object_event_callback_add(inst->gadget, EVAS_CALLBACK_MOUSE_WHEEL,
                                  _mouse_wheel_cb, inst);
   mixer_context->instances = eina_list_append(mixer_context->instances, inst);

   if (mixer_context->sink_default)
     _mixer_gadget_update();

   return gcc;
}

static void
_gc_shutdown(E_Gadcon_Client *gcc)
{
   Instance *inst;

   inst = gcc->data;
   if (inst->rebuild_job) ecore_job_del(inst->rebuild_job);
   _popup_del(inst);
   evas_object_del(inst->gadget);
   mixer_context->instances = eina_list_remove(mixer_context->instances, inst);
   free(inst);
}

static void
_gc_orient(E_Gadcon_Client *gcc, E_Gadcon_Orient orient EINA_UNUSED)
{
   e_gadcon_client_aspect_set(gcc, 16, 16);
   e_gadcon_client_min_size_set(gcc, 16, 16);
}

static const char *
_gc_label(const E_Gadcon_Client_Class *client_class EINA_UNUSED)
{
   return "Mixer";
}

static Evas_Object *
_gc_icon(const E_Gadcon_Client_Class *client_class EINA_UNUSED, Evas *evas)
{
   Evas_Object *o;
   char buf[4096] = { 0 };

   o = edje_object_add(evas);
   snprintf(buf, sizeof(buf), "%s/e-module-mixer.edj",
            e_module_dir_get(mixer_context->module));
   edje_object_file_set(o, buf, "icon");

   return o;
}

static const char *
_gc_id_new(const E_Gadcon_Client_Class *client_class EINA_UNUSED)
{
   return _gadcon_class.name;
}

static Eina_Bool
_sink_default_cb(void *data EINA_UNUSED, int type EINA_UNUSED,
                 void *info)
{
   Epulse_Event *ev = info;
   Eina_List *l;
   Sink *s;

   EINA_LIST_FOREACH(mixer_context->sinks, l, s)
     {
        if (s->index == ev->index)
          {
             mixer_context->sink_default = s;
             goto end;
          }
     }

   s = malloc(sizeof(*s));
   s->index = ev->index;
   s->volume = ev->volume;
   s->name = strdup(ev->name);
   s->mute = ev->mute;

   mixer_context->sinks = eina_list_append(mixer_context->sinks, s);
   mixer_context->sink_default = s;

 end:
   _mixer_gadget_update();
   return ECORE_CALLBACK_DONE;
}

static Eina_Bool
_sink_changed_cb(void *data EINA_UNUSED, int type EINA_UNUSED,
                 void *info)
{
   Epulse_Event *ev = info;
   Eina_List *l;
   Sink *s;
   Eina_Bool volume_changed;

   EINA_LIST_FOREACH(mixer_context->sinks, l, s)
     {
        if (ev->index == s->index)
          {
             volume_changed = (s->mute != ev->mute ||
                               !pa_cvolume_equal(&s->volume, &ev->volume))
                ? EINA_TRUE : EINA_FALSE;
             s->mute = ev->mute;
             s->volume = ev->volume;
             if (ev->index == mixer_context->sink_default->index)
               {
                  _mixer_gadget_update();
                  if (volume_changed)
                     _notify(s->mute ? 0 : PA_VOLUME_TO_INT(
                         pa_cvolume_avg(&mixer_context->sink_default->volume)));
               }
          }
     }

    return ECORE_CALLBACK_DONE;
 }

static Eina_Bool
_app_added_cb(void *data EINA_UNUSED, int type EINA_UNUSED, void *info)
{
   Epulse_Event_Sink_Input *ev = info;
   App *a;

   if (_app_find(ev->base.index)) return ECORE_CALLBACK_DONE;

   a = calloc(1, sizeof(App));
   EINA_SAFETY_ON_NULL_RETURN_VAL(a, ECORE_CALLBACK_DONE);
   a->index = ev->base.index;
   a->volume = ev->base.volume;
   a->mute = ev->base.mute;
   a->name = strdup(ev->app_name ? ev->app_name : "");
   a->added_at = ecore_time_get();
   _app_restore(a);

   mixer_context->apps = eina_list_append(mixer_context->apps, a);
   _apps_structure_changed();
   return ECORE_CALLBACK_DONE;
}

static Eina_Bool
_app_changed_cb(void *data EINA_UNUSED, int type EINA_UNUSED, void *info)
{
   Epulse_Event_Sink_Input *ev = info;
   Instance *inst;
   Eina_List *l, *ll;
   App_Row *r;
   App *a = _app_find(ev->base.index);

   if (!a) return ECORE_CALLBACK_DONE;

   a->volume = ev->base.volume;
   a->mute = ev->base.mute;
   /* some apps set their own volume right after creating the stream */
   if ((ecore_time_get() - a->added_at) < 1.5) _app_restore(a);

   EINA_LIST_FOREACH(mixer_context->instances, l, inst)
     EINA_LIST_FOREACH(inst->rows, ll, r)
       if (r->index == a->index) _app_row_update(r, a);

   return ECORE_CALLBACK_DONE;
}

static Eina_Bool
_app_removed_cb(void *data EINA_UNUSED, int type EINA_UNUSED, void *info)
{
   Epulse_Event_Sink_Input *ev = info;
   App *a = _app_find(ev->base.index);

   if (!a) return ECORE_CALLBACK_DONE;

   mixer_context->apps = eina_list_remove(mixer_context->apps, a);
   _app_free(a);
   _apps_structure_changed();
   return ECORE_CALLBACK_DONE;
}

 static Eina_Bool
 _disconnected_cb(void *data EINA_UNUSED, int type EINA_UNUSED,
                  void *info EINA_UNUSED)
 {
    Sink *s;
    App *a;

    EINA_LIST_FREE(mixer_context->sinks, s)
      {
         free(s->name);
         free(s);
      }

    mixer_context->sinks = NULL;
    mixer_context->sink_default = NULL;

    EINA_LIST_FREE(mixer_context->apps, a)
      _app_free(a);
    _mixer_gadget_update();

    return ECORE_CALLBACK_DONE;
 }

 static Eina_Bool
 _sink_added_cb(void *data EINA_UNUSED, int type EINA_UNUSED,
                void *info)
 {
    Epulse_Event *ev = info;
    Eina_List *l;
    Sink *s;

    EINA_LIST_FOREACH(mixer_context->sinks, l, s)
       if (s->index == ev->index)
          return ECORE_CALLBACK_DONE;

    s = malloc(sizeof(*s));
    s->index = ev->index;
    s->volume = ev->volume;
    s->name = strdup(ev->name);
    s->mute = ev->mute;

    mixer_context->sinks = eina_list_append(mixer_context->sinks, s);
    mixer_context->sink_default = s;
    return ECORE_CALLBACK_DONE;
 }

 static Eina_Bool
 _sink_removed_cb(void *data EINA_UNUSED, int type EINA_UNUSED,
                  void *info)
 {
    Epulse_Event *ev = info;
    Eina_List *l, *ll;
    Sink *s;
    Eina_Bool need_change_sink;

    need_change_sink = (ev->index == mixer_context->sink_default->index)
       ? EINA_TRUE : EINA_FALSE;

    EINA_LIST_FOREACH_SAFE(mixer_context->sinks, l, ll, s)
      {
         if (ev->index == s->index)
           {
              free(s->name);
              free(s);
              mixer_context->sinks =
                 eina_list_remove_list(mixer_context->sinks, l);
           }
      }

    if (need_change_sink)
      {
         s = mixer_context->sinks->data;
         mixer_context->sink_default = s;
         _mixer_gadget_update();
      }

    return ECORE_CALLBACK_DONE;
 }

 EAPI void *
 e_modapi_init(E_Module *m)
 {
    char buf[4096];

    epulse_module = m;

    EINA_SAFETY_ON_FALSE_RETURN_VAL(epulse_common_init("epulse_mod"),
                                    NULL);
    EINA_SAFETY_ON_FALSE_RETURN_VAL(epulse_init() > 0, NULL);
    if (!mixer_context)
      {
         mixer_context = E_NEW(Context, 1);

         mixer_context->sink_default_handler =
            ecore_event_handler_add(SINK_DEFAULT, _sink_default_cb, NULL);
         mixer_context->sink_changed_handler =
            ecore_event_handler_add(SINK_CHANGED, _sink_changed_cb, NULL);
         mixer_context->sink_added_handler =
            ecore_event_handler_add(SINK_ADDED, _sink_added_cb, NULL);
         mixer_context->sink_removed_handler =
            ecore_event_handler_add(SINK_REMOVED, _sink_removed_cb, NULL);
         mixer_context->app_added_handler =
            ecore_event_handler_add(SINK_INPUT_ADDED, _app_added_cb, NULL);
         mixer_context->app_changed_handler =
            ecore_event_handler_add(SINK_INPUT_CHANGED, _app_changed_cb, NULL);
         mixer_context->app_removed_handler =
            ecore_event_handler_add(SINK_INPUT_REMOVED, _app_removed_cb, NULL);
         mixer_context->disconnected_handler =
            ecore_event_handler_add(DISCONNECTED, _disconnected_cb, NULL);
         mixer_context->module = m;
         snprintf(buf, sizeof(buf), "%s/e-module-mixer.edj",
                  e_module_dir_get(mixer_context->module));
         mixer_context->theme = strdup(buf);
      }
    e_gadcon_provider_register(&_gadcon_class);
    _actions_register();

    return m;
 }

 EAPI int
 e_modapi_shutdown(E_Module *m EINA_UNUSED)
 {
    Sink *s;
    App *a;
    epulse_module = NULL;

    _actions_unregister();
    e_gadcon_provider_unregister((const E_Gadcon_Client_Class *)&_gadcon_class);

    if (mixer_context)
      {
         if (mixer_context->theme)
            free(mixer_context->theme);

        ecore_event_handler_del(mixer_context->sink_default_handler);
        ecore_event_handler_del(mixer_context->sink_changed_handler);
        ecore_event_handler_del(mixer_context->sink_added_handler);
        ecore_event_handler_del(mixer_context->sink_removed_handler);
        ecore_event_handler_del(mixer_context->app_added_handler);
        ecore_event_handler_del(mixer_context->app_changed_handler);
        ecore_event_handler_del(mixer_context->app_removed_handler);
        if (mixer_context->saved) eina_hash_free(mixer_context->saved);

        EINA_LIST_FREE(mixer_context->apps, a)
          _app_free(a);

        EINA_LIST_FREE(mixer_context->sinks, s)
          {
             free(s->name);
             free(s);
          }

        E_FREE(mixer_context);
     }

   epulse_common_shutdown();
   epulse_shutdown();
   return 1;
}

EAPI int
e_modapi_save(E_Module *m EINA_UNUSED)
{
   return 1;
}

static Eina_Bool
_mixer_popup_input_window_mouse_up_cb(void *data, int type EINA_UNUSED, void *event)
{
   Ecore_Event_Mouse_Button *ev = event;
   Instance *inst = data;

   if (ev->window != inst->input.win)
     return ECORE_CALLBACK_PASS_ON;

   _popup_del(inst);

   return ECORE_CALLBACK_PASS_ON;
}

static Eina_Bool
_mixer_popup_input_window_key_down_cb(void *data, int type EINA_UNUSED, void *event)
{
   Ecore_Event_Key *ev = event;
   Instance *inst = data;
   const char *keysym;

   if (ev->window != inst->input.win)
     return ECORE_CALLBACK_PASS_ON;

   keysym = ev->key;
   if (!strcmp(keysym, "Escape"))
      _popup_del(inst);
   else if (!strcmp(keysym, "m"))
     {
       if (inst->mute)
         _check_changed_cb(NULL, NULL, NULL);
       else
         _check_changed_cb(NULL, NULL, NULL);
     }

   return ECORE_CALLBACK_PASS_ON;
}

static void
_mixer_popup_input_window_destroy(Instance *inst)
{
   if (!inst->input.win) return;
   e_grabinput_release(0, inst->input.win);
   ecore_x_window_free(inst->input.win);
   inst->input.win = 0;

   ecore_event_handler_del(inst->input.mouse_up);
   inst->input.mouse_up = NULL;

   ecore_event_handler_del(inst->input.key_down);
   inst->input.key_down = NULL;

   ecore_event_handler_del(inst->input.wheel);
   inst->input.wheel = NULL;
}

static void
_mixer_popup_input_window_create(Instance *inst)
{
   Ecore_X_Window_Configure_Mask mask;
   Ecore_X_Window w, popup_w;
   E_Manager *man;

   man = e_manager_current_get();

   w = ecore_x_window_input_new(man->root, 0, 0, man->w, man->h);
   mask = (ECORE_X_WINDOW_CONFIGURE_MASK_STACK_MODE |
           ECORE_X_WINDOW_CONFIGURE_MASK_SIBLING);
   popup_w = inst->popup->win->evas_win;
   ecore_x_window_configure(w, mask, 0, 0, 0, 0, 0, popup_w,
                            ECORE_X_WINDOW_STACK_BELOW);
   ecore_x_window_show(w);

   inst->input.mouse_up =
     ecore_event_handler_add(ECORE_EVENT_MOUSE_BUTTON_UP,
                             _mixer_popup_input_window_mouse_up_cb, inst);
   inst->input.wheel =
     ecore_event_handler_add(ECORE_EVENT_MOUSE_WHEEL,
                             _mixer_popup_input_window_mouse_up_cb, inst);

   inst->input.key_down =
     ecore_event_handler_add(ECORE_EVENT_KEY_DOWN,
                             _mixer_popup_input_window_key_down_cb , inst);

     inst->input.win = w;
   e_grabinput_get(0, 0, inst->input.win);
}
