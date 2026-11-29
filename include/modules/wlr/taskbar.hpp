#pragma once

#include <sigc++/connection.h>
#include <gtkmm/popover.h>

#include <gdk/gdk.h>
#include <gdkmm/pixbuf.h>
#include <glibmm/refptr.h>
#include <gtkmm/box.h>
#include <gtkmm/button.h>
#include <gtkmm/icontheme.h>
#include <gtkmm/image.h>
#include <gtkmm/label.h>
#include <gtkmm/scrolledwindow.h>
#include <wayland-client.h>

#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AModule.hpp"
#include "bar.hpp"
#include "client.hpp"
#include "giomm/desktopappinfo.h"
#include "util/json.hpp"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"


namespace waybar::modules::wlr {

struct widget_geometry {
  int x, y, w, h;
};

class Taskbar;

class Task {
 public:
  Task(const waybar::Bar &, const Json::Value &, Taskbar *,
       struct zwlr_foreign_toplevel_handle_v1 *, struct wl_seat *);
  ~Task();

 public:
  enum State {
    MAXIMIZED = (1 << 0),
    MINIMIZED = (1 << 1),
    ACTIVE = (1 << 2),
    FULLSCREEN = (1 << 3),
    INVALID = (1 << 4)
  };
  // made public so TaskBar can reorder based on configuration.
  Gtk::Button button;
  struct widget_geometry minimize_hint;

 private:
  static uint32_t global_id;

 private:
  const waybar::Bar &bar_;
  const Json::Value &config_;
  Taskbar *tbar_;
  struct zwlr_foreign_toplevel_handle_v1 *handle_;
  struct wl_seat *seat_;

  uint32_t id_;

  Gtk::Box content_;
  Gtk::Image icon_;
  Gtk::Popover *preview_popover_ = nullptr;
  sigc::connection preview_hide_timeout_;
  sigc::connection preview_show_timeout_;
  unsigned int preview_capture_wait_count_ = 0;
  Gtk::ScrolledWindow *preview_scroll_ = nullptr;
  Gtk::Box *preview_box_ = nullptr;
  Gtk::Label text_before_;
  Gtk::Label text_after_;
  Glib::RefPtr<Gio::DesktopAppInfo> app_info_;
  bool button_visible_ = false;
  bool ignored_ = false;
  bool grouped_ = false;

// HERMES DRAG HOVER
  bool drag_hover_active_ = false;
  bool drag_hover_triggered_ = false;

  sigc::connection drag_hover_timeout_;
  sigc::connection drag_group_hide_timeout_;

  Gtk::Popover *drag_group_popover_ = nullptr;

  std::vector<std::shared_ptr<sigc::connection>> drag_row_timeouts_;

  bool with_icon_ = false;
  bool with_name_ = false;
  std::string format_before_;
  std::string format_after_;

  std::string format_tooltip_;

  std::string name_;
  std::string title_;
  std::string app_id_;
  uint32_t state_ = 0;

  int32_t drag_start_x;
  int32_t drag_start_y;
  int32_t drag_start_button = -1;

 private:
  std::string repr() const;
  std::string state_string(bool = false) const;
  void set_minimize_hint();
  void on_button_size_allocated(Gtk::Allocation &alloc);
  void set_app_info_from_app_id_list(const std::string &app_id_list);
  bool image_load_icon(Gtk::Image &image, const Glib::RefPtr<Gtk::IconTheme> &icon_theme,
                       Glib::RefPtr<Gio::DesktopAppInfo> app_info, int size);
  void hide_if_ignored();
  bool on_preview_capture_timeout();
  void show_preview();

 // HERMES DRAG HOVER
  bool handle_drag_motion(
      const Glib::RefPtr<Gdk::DragContext>& context,
      int x, int y, guint time
  );

  void handle_drag_leave(
      const Glib::RefPtr<Gdk::DragContext>& context,
      guint time
  );

  bool on_drag_hover_timeout();

  void show_drag_group_selector();

 public:
  /* Getter functions */
  uint32_t id() const { return id_; }
  std::string title() const { return title_; }
  std::string app_id() const { return app_id_; }
  uint32_t state() const { return state_; }
  bool maximized() const { return state_ & MAXIMIZED; }
  bool minimized() const { return state_ & MINIMIZED; }
  bool active() const { return state_ & ACTIVE; }
  bool fullscreen() const { return state_ & FULLSCREEN; }

  bool visible() const { return button_visible_; }

 public:
  /* Callbacks for the wlr protocol */
  void handle_title(const char *);
  void handle_app_id(const char *);
  void handle_output_enter(struct wl_output *);
  void handle_output_leave(struct wl_output *);
  void handle_state(struct wl_array *);
  void handle_done();
  void handle_closed();

  /* Callbacks for Gtk events */
  bool handle_clicked(GdkEventButton *);
  bool handle_button_release(GdkEventButton *);
  bool handle_motion_notify(GdkEventMotion *);
  bool handle_preview_enter(GdkEventCrossing *);
  bool handle_preview_leave(GdkEventCrossing *);
  void handle_drag_data_get(const Glib::RefPtr<Gdk::DragContext> &context,
                            Gtk::SelectionData &selection_data, guint info, guint time);
  void handle_drag_data_received(const Glib::RefPtr<Gdk::DragContext> &context, int x, int y,
                                 Gtk::SelectionData selection_data, guint info, guint time);

 public:
  bool operator==(const Task &) const;
  bool operator!=(const Task &) const;

 public:
  void update();

 public:
  /* Interaction with the tasks */
  void maximize(bool);
  void minimize(bool);
  void activate();
  void fullscreen(bool);
  void close();
  void show_menu(GdkEventButton *event);
};

using TaskPtr = std::unique_ptr<Task>;

struct HermesCaptureState;

class Taskbar : public waybar::AModule {
 public:
  Taskbar(const std::string &, const waybar::Bar &, const Json::Value &);
  ~Taskbar();
  void update();

 private:
  const waybar::Bar &bar_;
  Gtk::Box box_;
  std::vector<TaskPtr> tasks_;

  std::unordered_map<std::string, std::vector<Task *>> groups_;

  std::vector<Glib::RefPtr<Gtk::IconTheme>> icon_themes_;
  std::unordered_set<std::string> ignore_list_;
  std::map<std::string, std::string> app_ids_replace_map_;

  struct zwlr_foreign_toplevel_manager_v1 *manager_;
  struct wl_seat *seat_;

// HERMES: protocolos de miniaturas
  struct ext_foreign_toplevel_list_v1 *ext_toplevel_manager_ = nullptr;

  struct ext_foreign_toplevel_image_capture_source_manager_v1 *capture_source_manager_ = nullptr;

  struct ext_image_copy_capture_manager_v1 *capture_manager_ = nullptr;

  struct wl_shm *shm_ = nullptr;

std::unordered_map<struct ext_foreign_toplevel_handle_v1 *,
                   std::unique_ptr<HermesCaptureState>> capture_states_;


 public:
  /* Callbacks for global registration */
  void register_manager(struct wl_registry *, uint32_t name, uint32_t version);
  void register_seat(struct wl_registry *, uint32_t name, uint32_t version);

 void register_capture_globals(struct wl_registry *, uint32_t, const char *, uint32_t);

  void handle_capture_toplevel(struct ext_foreign_toplevel_handle_v1 *);

  void handle_capture_closed(struct ext_foreign_toplevel_handle_v1 *);
  Glib::RefPtr<Gdk::Pixbuf> get_capture_preview(
      const std::string &, const std::string &) const;
  void refresh_capture_previews(const std::string &app_id);
  bool capture_previews_ready(const std::string &app_id) const;

  /* Callbacks for the wlr protocol */
  void handle_toplevel_create(struct zwlr_foreign_toplevel_handle_v1 *);
  void handle_finished();

 public:
  void add_button(Gtk::Button &);
  void move_button(Gtk::Button &, int);
  void remove_button(Gtk::Button &);
  void remove_task(uint32_t);

  bool show_output(struct wl_output *) const;
  bool all_outputs() const;

  const std::vector<Glib::RefPtr<Gtk::IconTheme>> &icon_themes() const;
  const std::unordered_set<std::string> &ignore_list() const;
  const std::map<std::string, std::string> &app_ids_replace_map() const;

  bool has_visible_app(const std::string &app_id,
                     const Task *except = nullptr) const;

  void update_group_visibility(const std::string &app_id);

  void add_to_group(Task *task);
  void remove_from_group(Task *task);
  const std::vector<Task *> *group(const std::string &app_id) const;
  void refresh_group(const std::string &app_id);

};

} /* namespace waybar::modules::wlr */
