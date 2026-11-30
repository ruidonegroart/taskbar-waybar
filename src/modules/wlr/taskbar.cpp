#include "modules/wlr/taskbar.hpp"

#include <fmt/core.h>
#include <gdkmm/monitor.h>
#include <gio/gdesktopappinfo.h>
#include <giomm/desktopappinfo.h>
#include <gtkmm/icontheme.h>
#include <gtkmm/menu.h>
#include <gtkmm/menuitem.h>
#include <gtkmm/separatormenuitem.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <utility>
#include <cstddef>
#include <sys/mman.h>
#include <unistd.h>
#include <climits>
#include <gdkmm/pixbuf.h>

#include "gdkmm/general.h"
#include "glibmm/error.h"
#include "glibmm/fileutils.h"

#include <glibmm/main.h>

#include "glibmm/refptr.h"
#include "util/format.hpp"
#include "util/gtk_icon.hpp"
#include "util/rewrite_string.hpp"
#include "util/string.hpp"

namespace waybar::modules::wlr {

// HERMES: estado de captura individual por ventana.
struct HermesCaptureState
{
    Taskbar *owner = nullptr;

    ext_image_capture_source_v1 *source = nullptr;

    ext_image_copy_capture_session_v1 *session = nullptr;
    ext_image_copy_capture_frame_v1 *frame = nullptr;

    wl_shm *shm = nullptr;
    wl_buffer *buffer = nullptr;

    void *shm_data = nullptr;
    size_t shm_size = 0;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    std::vector<uint32_t> shm_formats;

    bool have_size = false;
    bool have_format = false;
    bool captured = false;

    std::string app_id;
    std::string title;

    Glib::RefPtr<Gdk::Pixbuf> pixbuf;

    ~HermesCaptureState()
    {
        if (frame)
            ext_image_copy_capture_frame_v1_destroy(frame);

        if (session)
            ext_image_copy_capture_session_v1_destroy(session);

        if (source)
            ext_image_capture_source_v1_destroy(source);

        if (buffer)
            wl_buffer_destroy(buffer);

        if (shm_data && shm_data != MAP_FAILED)
            munmap(shm_data, shm_size);
    }
};

// HERMES: crear un búfer de memoria compartida para la captura.
static bool hermes_capture_create_buffer(HermesCaptureState *state)
{
    if (!state || !state->shm || !state->width || !state->height ||
        !state->have_format || !state->have_size)
        return false;

    if (state->width > static_cast<uint32_t>(INT_MAX / 4))
        return false;

    const uint32_t stride = state->width * 4;
    const uint64_t total_size =
        static_cast<uint64_t>(stride) * state->height;

    if (total_size > static_cast<uint64_t>(INT_MAX))
        return false;

    const size_t size = static_cast<size_t>(total_size);

    char filename[] = "/tmp/hermes-capture-XXXXXX";
    int fd = mkstemp(filename);

    if (fd < 0)
    {
        spdlog::error("[HERMES][CAPTURE] No se pudo crear memoria temporal");
        return false;
    }

    unlink(filename);

    if (ftruncate(fd, static_cast<off_t>(size)) < 0)
    {
        close(fd);
        return false;
    }

    void *memory = mmap(
        nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    if (memory == MAP_FAILED)
    {
        close(fd);
        return false;
    }

    wl_shm_pool *pool =
        wl_shm_create_pool(state->shm, fd, static_cast<int32_t>(size));

    close(fd);

    if (!pool)
    {
        munmap(memory, size);
        return false;
    }

    state->buffer = wl_shm_pool_create_buffer(
        pool,
        0,
        static_cast<int32_t>(state->width),
        static_cast<int32_t>(state->height),
        static_cast<int32_t>(stride),
        state->format);

    wl_shm_pool_destroy(pool);

    if (!state->buffer)
    {
        munmap(memory, size);
        return false;
    }

    state->shm_data = memory;
    state->shm_size = size;

    spdlog::info(
        "[HERMES][CAPTURE] Búfer creado: {}x{}",
        state->width,
        state->height);

    return true;
}

extern const struct ext_image_copy_capture_frame_v1_listener
    hermes_capture_frame_listener;

// HERMES: solicitar un fotograma.
static void hermes_capture_request_frame(HermesCaptureState *state)
{
    if (!state || !state->session || !state->buffer || state->frame)
        return;

    state->frame =
        ext_image_copy_capture_session_v1_create_frame(state->session);

    if (!state->frame)
    {
        state->captured = true;
        return;
    }
    ext_image_copy_capture_frame_v1_add_listener(
        state->frame,
        &hermes_capture_frame_listener,
        state);

    ext_image_copy_capture_frame_v1_attach_buffer(
        state->frame, state->buffer);

    ext_image_copy_capture_frame_v1_damage_buffer(
        state->frame, 0, 0,
        static_cast<int32_t>(state->width),
        static_cast<int32_t>(state->height));

    ext_image_copy_capture_frame_v1_capture(state->frame);
}

// HERMES: recibir dimensiones de la ventana.
static void hermes_capture_buffer_size(
    void *data,
    ext_image_copy_capture_session_v1 *session,
    uint32_t width,
    uint32_t height)
{
    auto *state = static_cast<HermesCaptureState *>(data);
    if (!state || state->session != session)
        return;

    state->width = width;
    state->height = height;
    state->have_size = true;
}

// HERMES: seleccionar formato compatible con memoria compartida.
// HERMES: registrar todos los formatos SHM anunciados por wlroots.
static void hermes_capture_shm_format(
    void *data,
    ext_image_copy_capture_session_v1 *session,
    uint32_t format)
{
    auto *state = static_cast<HermesCaptureState *>(data);
    if (!state || state->session != session)
        return;

    if (std::find(state->shm_formats.begin(), state->shm_formats.end(), format) ==
        state->shm_formats.end())
    {
        state->shm_formats.push_back(format);
    }

    spdlog::info(
        "[HERMES][CAPTURE] Formato SHM anunciado: 0x{:08x}", format);
}


static void hermes_capture_dmabuf_device(
    void *data,
    ext_image_copy_capture_session_v1 *session,
    wl_array *device)
{
}

static void hermes_capture_dmabuf_format(
    void *data,
    ext_image_copy_capture_session_v1 *session,
    uint32_t format,
    wl_array *modifiers)
{
}

// HERMES: todas las restricciones de captura fueron recibidas.
// HERMES: elegir un formato SHM que el conversor pueda interpretar.
static bool hermes_capture_select_shm_format(HermesCaptureState *state)
{
    if (!state)
        return false;

    const uint32_t preferred_formats[] = {
        WL_SHM_FORMAT_XRGB8888,
        WL_SHM_FORMAT_ARGB8888,
        WL_SHM_FORMAT_XBGR8888,
        WL_SHM_FORMAT_ABGR8888,
    };

    for (uint32_t candidate : preferred_formats)
    {
        if (std::find(state->shm_formats.begin(), state->shm_formats.end(), candidate) !=
            state->shm_formats.end())
        {
            state->format = candidate;
            state->have_format = true;
            return true;
        }
    }

    state->have_format = false;
    return false;
}

// HERMES: todas las restricciones de captura fueron recibidas.
static void hermes_capture_session_done(
    void *data,
    ext_image_copy_capture_session_v1 *session)
{
    auto *state = static_cast<HermesCaptureState *>(data);
    if (!state || state->session != session)
        return;

    if (!state->have_size || state->width == 0 || state->height == 0)
    {
        spdlog::warn("[HERMES][CAPTURE] La sesión no entregó dimensiones válidas");
        state->captured = true;
        return;
    }

    if (!hermes_capture_select_shm_format(state))
    {
        spdlog::warn(
            "[HERMES][CAPTURE] No hay formato SHM compatible ({} formatos anunciados)",
            state->shm_formats.size());
        state->captured = true;
        return;
    }

    spdlog::info(
        "[HERMES][CAPTURE] Formato seleccionado: 0x{:08x}, tamaño: {}x{}",
        state->format, state->width, state->height);

    if (!state->buffer)
    {
        if (!hermes_capture_create_buffer(state))
        {
            state->captured = true;
            return;
        }
    }

    hermes_capture_request_frame(state);
}


static void hermes_capture_session_stopped(
    void *data,
    ext_image_copy_capture_session_v1 *session)
{
    auto *state = static_cast<HermesCaptureState *>(data);
    if (!state || state->session != session)
        return;

    ext_image_copy_capture_session_v1_destroy(state->session);
    state->session = nullptr;
    state->captured = true;
}

static const struct ext_image_copy_capture_session_v1_listener
    hermes_capture_session_listener = {
        .buffer_size = hermes_capture_buffer_size,
        .shm_format = hermes_capture_shm_format,
        .dmabuf_device = hermes_capture_dmabuf_device,
        .dmabuf_format = hermes_capture_dmabuf_format,
        .done = hermes_capture_session_done,
        .stopped = hermes_capture_session_stopped,
    };

// HERMES: metadatos del fotograma.
static void hermes_capture_frame_transform(
    void *data,
    ext_image_copy_capture_frame_v1 *frame,
    uint32_t transform)
{
}

static void hermes_capture_frame_damage(
    void *data,
    ext_image_copy_capture_frame_v1 *frame,
    int32_t x,
    int32_t y,
    int32_t width,
    int32_t height)
{
}

static void hermes_capture_frame_presentation_time(
    void *data,
    ext_image_copy_capture_frame_v1 *frame,
    uint32_t tv_sec_hi,
    uint32_t tv_sec_lo,
    uint32_t tv_nsec)
{
}

// HERMES: convertir el fotograma recibido en un Gdk::Pixbuf.
static void hermes_capture_frame_ready(
    void *data,
    ext_image_copy_capture_frame_v1 *frame)
{
    auto *state = static_cast<HermesCaptureState *>(data);

    if (state && state->shm_data && state->width && state->height)
    {
        const bool alpha =
            state->format == WL_SHM_FORMAT_ARGB8888 ||
            state->format == WL_SHM_FORMAT_ABGR8888;
        const bool bgra_memory =
            state->format == WL_SHM_FORMAT_ARGB8888 ||
            state->format == WL_SHM_FORMAT_XRGB8888;

        auto pixbuf = Gdk::Pixbuf::create(
            Gdk::COLORSPACE_RGB,
            alpha,
            8,
            static_cast<int>(state->width),
            static_cast<int>(state->height));

        if (pixbuf)
        {
            const auto *source =
                static_cast<const uint8_t *>(state->shm_data);

            auto *destination = pixbuf->get_pixels();

            const int destination_stride = pixbuf->get_rowstride();
            const int channels = pixbuf->get_n_channels();
            const uint32_t source_stride = state->width * 4;

            for (uint32_t y = 0; y < state->height; ++y)
            {
                for (uint32_t x = 0; x < state->width; ++x)
                {
                    const auto *src =
                        source + y * source_stride + x * 4;

                    auto *dst =
                        destination + y * destination_stride + x * channels;

#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                    if (bgra_memory)
                    {
                        dst[0] = src[2];
                        dst[1] = src[1];
                        dst[2] = src[0];
                    }
                    else
                    {
                        dst[0] = src[0];
                        dst[1] = src[1];
                        dst[2] = src[2];
                    }

                    if (alpha)
                        dst[3] = src[3];
#else
                    if (bgra_memory)
                    {
                        dst[0] = src[1];
                        dst[1] = src[2];
                        dst[2] = src[3];
                    }
                    else
                    {
                        dst[0] = src[3];
                        dst[1] = src[2];
                        dst[2] = src[1];
                    }

                    if (alpha)
                        dst[3] = src[0];
#endif
                }
            }

            const double factor = std::min(
                1.0,
                std::min(
                    480.0 / pixbuf->get_width(),
                    270.0 / pixbuf->get_height()));

            const int preview_width = std::max(
                1, static_cast<int>(pixbuf->get_width() * factor));

            const int preview_height = std::max(
                1, static_cast<int>(pixbuf->get_height() * factor));

            auto preview = pixbuf->scale_simple(
                preview_width,
                preview_height,
                Gdk::InterpType::INTERP_BILINEAR);

            state->pixbuf = preview ? preview : pixbuf;

            spdlog::info("[HERMES][CAPTURE] Imagen recibida correctamente");
        }
    }

    if (state)
    {
        if (!state->pixbuf)
        {
            spdlog::warn(
                "[HERMES][CAPTURE] El fotograma llegó, pero no pudo convertirse en una imagen");
        }

        // La respuesta del protocolo terminó, incluso si no se pudo crear el Pixbuf.
        state->captured = true;
        state->frame = nullptr;
    }

    if (frame)
        ext_image_copy_capture_frame_v1_destroy(frame);
}

// HERMES: gestionar errores de captura.
static void hermes_capture_frame_failed(
    void *data,
    ext_image_copy_capture_frame_v1 *frame,
    uint32_t reason)
{
    auto *state = static_cast<HermesCaptureState *>(data);

    spdlog::warn(
        "[HERMES][CAPTURE] Falló la captura. Motivo: {}",
        reason);

    if (state)
    {
        state->frame = nullptr;
        state->captured = true;
    }

    ext_image_copy_capture_frame_v1_destroy(frame);
}

const struct ext_image_copy_capture_frame_v1_listener
    hermes_capture_frame_listener = {
        .transform = hermes_capture_frame_transform,
        .damage = hermes_capture_frame_damage,
        .presentation_time = hermes_capture_frame_presentation_time,
        .ready = hermes_capture_frame_ready,
        .failed = hermes_capture_frame_failed,
    };

/* Icon loading functions */
static std::vector<std::string> search_prefix() {
  std::vector<std::string> prefixes = {""};

  std::string home_dir = std::getenv("HOME");
  prefixes.push_back(home_dir + "/.local/share/");

  auto xdg_data_dirs = std::getenv("XDG_DATA_DIRS");
  if (!xdg_data_dirs) {
    prefixes.emplace_back("/usr/share/");
    prefixes.emplace_back("/usr/local/share/");
  } else {
    std::string xdg_data_dirs_str(xdg_data_dirs);
    size_t start = 0, end = 0;

    do {
      end = xdg_data_dirs_str.find(':', start);
      auto p = xdg_data_dirs_str.substr(start, end - start);
      prefixes.push_back(trim(p) + "/");

      start = end == std::string::npos ? end : end + 1;
    } while (end != std::string::npos);
  }

  for (auto &p : prefixes) spdlog::debug("Using 'desktop' search path prefix: {}", p);

  return prefixes;
}

static Glib::RefPtr<Gdk::Pixbuf> load_icon_from_file(std::string icon_path, int size) {
  try {
    auto pb = Gdk::Pixbuf::create_from_file(icon_path, size, size);
    return pb;
  } catch (...) {
    return {};
  }
}

static Glib::RefPtr<Gio::DesktopAppInfo> get_app_info_by_name(const std::string &app_id) {
  static std::vector<std::string> prefixes = search_prefix();

  std::vector<std::string> app_folders = {"", "applications/", "applications/kde/",
                                          "applications/org.kde."};

  std::vector<std::string> suffixes = {"", ".desktop"};

  for (auto &prefix : prefixes) {
    for (auto &folder : app_folders) {
      for (auto &suffix : suffixes) {
        auto app_info_ =
            Gio::DesktopAppInfo::create_from_filename(prefix + folder + app_id + suffix);
        if (!app_info_) {
          continue;
        }

        return app_info_;
      }
    }
  }

  return {};
}

Glib::RefPtr<Gio::DesktopAppInfo> get_desktop_app_info(const std::string &app_id) {
  auto app_info = get_app_info_by_name(app_id);
  if (app_info) {
    return app_info;
  }

  std::string desktop_file = "";

  gchar ***desktop_list = g_desktop_app_info_search(app_id.c_str());
  if (desktop_list != nullptr && desktop_list[0] != nullptr) {
    for (size_t i = 0; desktop_list[0][i]; i++) {
      if (desktop_file == "") {
        desktop_file = desktop_list[0][i];
      } else {
        auto tmp_info = Gio::DesktopAppInfo::create(desktop_list[0][i]);
        if (!tmp_info)
          // see https://github.com/Alexays/Waybar/issues/1446
          continue;

        auto startup_class = tmp_info->get_startup_wm_class();
        if (startup_class == app_id) {
          desktop_file = desktop_list[0][i];
          break;
        }
      }
    }
    g_strfreev(desktop_list[0]);
  }
  g_free(desktop_list);

  return get_app_info_by_name(desktop_file);
}

void Task::set_app_info_from_app_id_list(const std::string &app_id_list) {
  std::string app_id;
  std::istringstream stream(app_id_list);

  /* Wayfire sends a list of app-id's in space separated format, other compositors
   * send a single app-id, but in any case this works fine */
  while (stream >> app_id) {
    app_info_ = get_desktop_app_info(app_id);
    if (app_info_) {
      return;
    }

    auto lower_app_id = app_id;
    std::transform(lower_app_id.begin(), lower_app_id.end(), lower_app_id.begin(),
                   [](char c) { return std::tolower(c); });
    app_info_ = get_desktop_app_info(lower_app_id);
    if (app_info_) {
      return;
    }

    size_t start = 0, end = app_id.size();
    start = app_id.rfind(".", end);
    std::string app_name = app_id.substr(start + 1, app_id.size());
    app_info_ = get_desktop_app_info(app_name);
    if (app_info_) {
      return;
    }

    start = app_id.find("-");
    app_name = app_id.substr(0, start);
    app_info_ = get_desktop_app_info(app_name);
  }
}

static std::string get_icon_name_from_icon_theme(const Glib::RefPtr<Gtk::IconTheme> &icon_theme,
                                                 const std::string &app_id) {
  if (icon_theme->lookup_icon(app_id, 24)) return app_id;

  return "";
}

bool Task::image_load_icon(Gtk::Image &image, const Glib::RefPtr<Gtk::IconTheme> &icon_theme,
                           Glib::RefPtr<Gio::DesktopAppInfo> app_info, int size) {
  std::string ret_icon_name = "unknown";
  if (app_info) {
    std::string icon_name =
        get_icon_name_from_icon_theme(icon_theme, app_info->get_startup_wm_class());
    if (!icon_name.empty()) {
      ret_icon_name = icon_name;
    } else {
      if (app_info->get_icon()) {
        ret_icon_name = app_info->get_icon()->to_string();
      }
    }
  }

  Glib::RefPtr<Gdk::Pixbuf> pixbuf;
  auto scaled_icon_size = size * image.get_scale_factor();

  try {
    pixbuf = icon_theme->load_icon(ret_icon_name, scaled_icon_size, Gtk::ICON_LOOKUP_FORCE_SIZE);
    spdlog::debug("{} Loaded icon '{}'", repr(), ret_icon_name);
  } catch (...) {
    if (Glib::file_test(ret_icon_name, Glib::FILE_TEST_EXISTS)) {
      pixbuf = load_icon_from_file(ret_icon_name, scaled_icon_size);
      spdlog::debug("{} Loaded icon from file '{}'", repr(), ret_icon_name);
    } else {
      try {
        pixbuf = DefaultGtkIconThemeWrapper::load_icon(
            "image-missing", scaled_icon_size, Gtk::IconLookupFlags::ICON_LOOKUP_FORCE_SIZE);
        spdlog::debug("{} Loaded icon from resource", repr());
      } catch (...) {
        pixbuf = {};
        spdlog::debug("{} Unable to load icon.", repr());
      }
    }
  }

  if (pixbuf) {
    if (pixbuf->get_width() != scaled_icon_size) {
      int width = scaled_icon_size * pixbuf->get_width() / pixbuf->get_height();
      pixbuf = pixbuf->scale_simple(width, scaled_icon_size, Gdk::InterpType::INTERP_BILINEAR);
    }
    auto surface = Gdk::Cairo::create_surface_from_pixbuf(pixbuf, image.get_scale_factor(),
                                                          image.get_window());
    image.set(surface);
    return true;
  }

  return false;
}

/* Task class implementation */
uint32_t Task::global_id = 0;

static void tl_handle_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle,
                            const char *title) {
  return static_cast<Task *>(data)->handle_title(title);
}

static void tl_handle_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle,
                             const char *app_id) {
  return static_cast<Task *>(data)->handle_app_id(app_id);
}

static void tl_handle_output_enter(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle,
                                   struct wl_output *output) {
  return static_cast<Task *>(data)->handle_output_enter(output);
}

static void tl_handle_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle,
                                   struct wl_output *output) {
  return static_cast<Task *>(data)->handle_output_leave(output);
}

static void tl_handle_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle,
                            struct wl_array *state) {
  return static_cast<Task *>(data)->handle_state(state);
}

static void tl_handle_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle) {
  return static_cast<Task *>(data)->handle_done();
}

static void tl_handle_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle,
                             struct zwlr_foreign_toplevel_handle_v1 *parent) {
  /* This is explicitly left blank */
}

static void tl_handle_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle) {
  return static_cast<Task *>(data)->handle_closed();
}

static const struct zwlr_foreign_toplevel_handle_v1_listener toplevel_handle_impl = {
    .title = tl_handle_title,
    .app_id = tl_handle_app_id,
    .output_enter = tl_handle_output_enter,
    .output_leave = tl_handle_output_leave,
    .state = tl_handle_state,
    .done = tl_handle_done,
    .closed = tl_handle_closed,
    .parent = tl_handle_parent,
};

static const std::vector<Gtk::TargetEntry> target_entries = {
    Gtk::TargetEntry("WAYBAR_TOPLEVEL", Gtk::TARGET_SAME_APP, 0)};

static bool has_uri_list_target(
    const Glib::RefPtr<Gdk::DragContext>& context)
{
    GList* targets =
        gdk_drag_context_list_targets(context->gobj());

    const GdkAtom uri_list =
        gdk_atom_intern_static_string("text/uri-list");

    for (GList* item = targets; item != nullptr; item = item->next)
    {
        if (static_cast<GdkAtom>(item->data) == uri_list)
        {
            return true;
        }
    }

    return false;
}

Task::Task(const waybar::Bar &bar, const Json::Value &config, Taskbar *tbar,
           struct zwlr_foreign_toplevel_handle_v1 *tl_handle, struct wl_seat *seat)
    : bar_{bar},
      config_{config},
      tbar_{tbar},
      handle_{tl_handle},
      seat_{seat},
      id_{global_id++},
      content_{bar.orientation, 0} {
  zwlr_foreign_toplevel_handle_v1_add_listener(handle_, &toplevel_handle_impl, this);

  button.set_relief(Gtk::RELIEF_NONE);

  content_.add(text_before_);
  content_.add(icon_);
  content_.add(text_after_);

  content_.show();
  button.add(content_);

  // HERMES: popover compacto; el contenido largo queda dentro del scroll.
  preview_popover_ = Gtk::make_managed<Gtk::Popover>();
  preview_popover_->set_relative_to(button);
  preview_popover_->set_position(Gtk::POS_BOTTOM);
  gtk_popover_set_modal(preview_popover_->gobj(), FALSE);
  preview_popover_->set_border_width(6);

  preview_scroll_ = Gtk::make_managed<Gtk::ScrolledWindow>();
  preview_scroll_->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_NEVER);

  preview_box_ = Gtk::make_managed<Gtk::Box>(
      Gtk::ORIENTATION_HORIZONTAL, 2);
  preview_scroll_->add(*preview_box_);
  preview_popover_->add(*preview_scroll_);
  preview_popover_->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK);
  preview_popover_->signal_enter_notify_event().connect(
      sigc::mem_fun(*this, &Task::handle_preview_enter), false);
  preview_popover_->signal_leave_notify_event().connect(
      sigc::mem_fun(*this, &Task::handle_preview_leave), false);

  format_before_.clear();
  format_after_.clear();

  if (config_["format"].isString()) {
    /* The user defined a format string, use it */
    auto format = config_["format"].asString();
    if (format.find("{name}") != std::string::npos) {
      with_name_ = true;
    }

    auto icon_pos = format.find("{icon}");
    if (icon_pos == 0) {
      with_icon_ = true;
      format_after_ = format.substr(6);
    } else if (icon_pos == std::string::npos) {
      format_before_ = format;
    } else {
      with_icon_ = true;
      format_before_ = format.substr(0, icon_pos);
      format_after_ = format.substr(icon_pos + 6);
    }
  } else {
    /* The default is to only show the icon */
    with_icon_ = true;
  }

  if (app_id_.empty()) {
    handle_app_id("unknown");
  }

  /* Strip spaces at the beginning and end of the format strings */
  format_tooltip_.clear();
  if (!config_["tooltip"].isBool() || config_["tooltip"].asBool()) {
    if (config_["tooltip-format"].isString())
      format_tooltip_ = config_["tooltip-format"].asString();
    else
      format_tooltip_ = "{title}";
  }

  /* Handle click events if configured */
  if (config_["on-click"].isString() || config_["on-click-middle"].isString() ||
      config_["on-click-right"].isString()) {
  }

  button.add_events(Gdk::BUTTON_PRESS_MASK | Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK);
  button.signal_button_release_event().connect(sigc::mem_fun(*this, &Task::handle_clicked), false);

  button.signal_motion_notify_event().connect(sigc::mem_fun(*this, &Task::handle_motion_notify),
                                              false);
  button.signal_enter_notify_event().connect(
      sigc::mem_fun(*this, &Task::handle_preview_enter), false);

  button.signal_leave_notify_event().connect(
      sigc::mem_fun(*this, &Task::handle_preview_leave), false);


  button.drag_source_set(target_entries, Gdk::BUTTON1_MASK, Gdk::ACTION_MOVE);
  button.drag_dest_set(target_entries, Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_MOVE);

// HERMES: seguimiento de arrastre externo
gtk_drag_dest_set_track_motion(GTK_WIDGET(button.gobj()), TRUE);

button.signal_drag_motion().connect(
    sigc::mem_fun(*this, &Task::handle_drag_motion), false);

button.signal_drag_leave().connect(
    sigc::mem_fun(*this, &Task::handle_drag_leave), false);

  button.signal_drag_data_get().connect(sigc::mem_fun(*this, &Task::handle_drag_data_get), false);
  button.signal_drag_data_received().connect(sigc::mem_fun(*this, &Task::handle_drag_data_received),
                                             false);
}

Task::~Task() {

  if (preview_hide_timeout_.connected())
    preview_hide_timeout_.disconnect();
  if (preview_show_timeout_.connected())
    preview_show_timeout_.disconnect();

 if (drag_hover_timeout_.connected())
      drag_hover_timeout_.disconnect();

  if (handle_) {
    zwlr_foreign_toplevel_handle_v1_destroy(handle_);
    handle_ = nullptr;
  }
  if (button_visible_) {
    tbar_->remove_button(button);
    button_visible_ = false;
  }
}

std::string Task::repr() const {
  std::stringstream ss;
  ss << "Task (" << id_ << ") " << title_ << " [" << app_id_ << "] <" << (active() ? "A" : "a")
     << (maximized() ? "M" : "m") << (minimized() ? "I" : "i") << (fullscreen() ? "F" : "f") << ">";

  return ss.str();
}

std::string Task::state_string(bool shortened) const {
  std::stringstream ss;
  if (shortened)
    ss << (minimized() ? "m" : "") << (maximized() ? "M" : "") << (active() ? "A" : "")
       << (fullscreen() ? "F" : "");
  else
    ss << (minimized() ? "minimized " : "") << (maximized() ? "maximized " : "")
       << (active() ? "active " : "") << (fullscreen() ? "fullscreen " : "");

  std::string res = ss.str();
  if (shortened || res.empty())
    return res;
  else
    return res.substr(0, res.size() - 1);
}

void Task::handle_title(const char *title) {
  title_ = title;
  hide_if_ignored();
}

void Task::set_minimize_hint() {
  zwlr_foreign_toplevel_handle_v1_set_rectangle(handle_, bar_.surface, minimize_hint.x,
                                                minimize_hint.y, minimize_hint.w, minimize_hint.h);
}

void Task::hide_if_ignored() {
  if (tbar_->ignore_list().count(app_id_) || tbar_->ignore_list().count(title_)) {
    ignored_ = true;
    if (button_visible_) {
      auto output = gdk_wayland_monitor_get_wl_output(bar_.output->monitor->gobj());
      handle_output_leave(output);
    }
  } else {
    bool is_was_ignored = ignored_;
    ignored_ = false;
    if (is_was_ignored) {
      auto output = gdk_wayland_monitor_get_wl_output(bar_.output->monitor->gobj());
      handle_output_enter(output);
    }
  }
}

void Task::handle_app_id(const char *app_id) {
  if (app_id_.empty()) {
    spdlog::debug(fmt::format("Task ({}) setting app_id to {}", id_, app_id));
  } else {
    spdlog::debug(fmt::format("Task ({}) overwriting app_id '{}' with '{}'", id_, app_id_, app_id));
  }
  app_id_ = app_id;

spdlog::info(
    "[HERMES] APP_ID"
    " | task={} | app_id='{}' | title='{}'",
    id_,
    app_id_,
    title_); 

 hide_if_ignored();

  auto ids_replace_map = tbar_->app_ids_replace_map();
  if (ids_replace_map.count(app_id_)) {
    auto replaced_id = ids_replace_map[app_id_];
    spdlog::debug(
        fmt::format("Task ({}) [{}] app_id was replaced with {}", id_, app_id_, replaced_id));
    app_id_ = replaced_id;
  }

const bool was_grouped = grouped_;
if (was_grouped) {
    // Remove using the Task pointer: app_id_ may already have changed.
    tbar_->remove_from_group(this);
    grouped_ = false;
}

spdlog::info(
    "[HERMES] ADD_TO_GROUP"
    " | task={} | app_id='{}' | grouped={}",
    id_,
    app_id_,
    grouped_);

  // Reinsert the task under its new app_id before any early return below.
  if (was_grouped) {
    tbar_->add_to_group(this);
    grouped_ = true;
  }

if (!with_icon_ && !with_name_) {
    return;
}


  set_app_info_from_app_id_list(app_id_);
  name_ = app_info_ ? app_info_->get_display_name() : app_id;

  if (!with_icon_) {
    return;
  }

  int icon_size = config_["icon-size"].isInt() ? config_["icon-size"].asInt() : 16;
  bool found = false;
  for (auto &icon_theme : tbar_->icon_themes()) {
    if (image_load_icon(icon_, icon_theme, app_info_, icon_size)) {
      found = true;
      break;
    }
  }

  if (found)
    icon_.show();
  else
    spdlog::debug("Couldn't find icon for {}", app_id_);
}

void Task::on_button_size_allocated(Gtk::Allocation &alloc) {
  gtk_widget_translate_coordinates(GTK_WIDGET(button.gobj()), GTK_WIDGET(bar_.window.gobj()), 0, 0,
                                   &minimize_hint.x, &minimize_hint.y);
  minimize_hint.w = button.get_width();
  minimize_hint.h = button.get_height();
}

void Task::handle_output_enter(struct wl_output *output) {
  if (ignored_) {
    spdlog::debug("{} is ignored", repr());
    return;
  }

  spdlog::debug("{} entered output {}", repr(), (void *)output);

if (!button_visible_ && (tbar_->all_outputs() || tbar_->show_output(output))) {

/* PRUEBA HERMES */

button.signal_size_allocate().connect_notify(
    sigc::mem_fun(this, &Task::on_button_size_allocated));

tbar_->add_button(button);
button.show();
button_visible_ = true;

if (!grouped_) {

    spdlog::info(
        "[HERMES] GROUPING task={} app_id='{}'",
        id_,
        app_id_);
	
    tbar_->add_to_group(this);
    grouped_ = true;
}

spdlog::debug("{} now visible on {}", repr(), bar_.output->name);


}

}

void Task::handle_output_leave(struct wl_output *output) {
  spdlog::debug("{} left output {}", repr(), (void *)output);

  if (button_visible_ && !tbar_->all_outputs() && tbar_->show_output(output)) {
    /* The task left the output of the current bar, make the button invisible */
    tbar_->remove_button(button);
    button.hide();
    button_visible_ = false;
    spdlog::debug("{} now invisible on {}", repr(), bar_.output->name);
  }
}

void Task::handle_state(struct wl_array *state) {
  state_ = 0;
  size_t size = state->size / sizeof(uint32_t);
  for (size_t i = 0; i < size; ++i) {
    auto entry = static_cast<uint32_t *>(state->data)[i];
    if (entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED) state_ |= MAXIMIZED;
    if (entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) state_ |= MINIMIZED;
    if (entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) state_ |= ACTIVE;
    if (entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) state_ |= FULLSCREEN;
  }
}

void Task::handle_done() {
  spdlog::debug("{} changed", repr());

  if (state_ & MAXIMIZED) {
    button.get_style_context()->add_class("maximized");
  } else if (!(state_ & MAXIMIZED)) {
    button.get_style_context()->remove_class("maximized");
  }

  if (state_ & MINIMIZED) {
    button.get_style_context()->add_class("minimized");
  } else if (!(state_ & MINIMIZED)) {
    button.get_style_context()->remove_class("minimized");
  }

  if (state_ & ACTIVE) {
    button.get_style_context()->add_class("active");
  } else if (!(state_ & ACTIVE)) {
    button.get_style_context()->remove_class("active");
  }

  if (state_ & FULLSCREEN) {
    button.get_style_context()->add_class("fullscreen");
  } else if (!(state_ & FULLSCREEN)) {
    button.get_style_context()->remove_class("fullscreen");
  }

  if (config_["active-first"].isBool() && config_["active-first"].asBool() && active())
    tbar_->move_button(button, 0);

  tbar_->dp.emit();
}

void Task::handle_closed() {
  spdlog::debug("{} closed", repr());

spdlog::info(
      "[HERMES][HANDLE_CLOSED] task={} app_id='{}' title='{}' visible={}",
      id_,
      app_id_,
      title_,
      button_visible_);


  tbar_->remove_from_group(this);

  zwlr_foreign_toplevel_handle_v1_destroy(handle_);
  handle_ = nullptr;
  if (button_visible_) {
    tbar_->remove_button(button);
    button_visible_ = false;
  }
  tbar_->remove_task(id_);
}

bool Task::handle_clicked(GdkEventButton *bt) {
  /* filter out additional events for double/triple clicks */
  if (bt->type == GDK_BUTTON_PRESS) {
    /* save where the button press occurred in case it becomes a drag */
    drag_start_button = bt->button;
    drag_start_x = bt->x;
    drag_start_y = bt->y;
  }

  std::string action;
  

  if (config_["on-click"].isString() && bt->button == 1)
    action = config_["on-click"].asString();
  else if (config_["on-click-middle"].isString() && bt->button == 2)
    action = config_["on-click-middle"].asString();
  else if (config_["on-click-right"].isString() && bt->button == 3)
    action = config_["on-click-right"].asString();


  if (action.empty())
    return true;
  else if (action == "activate")
    activate();
  else if (action == "minimize")
  {
    set_minimize_hint();
    minimize(!minimized());
  }
  else if (action == "minimize-raise")
  {
    set_minimize_hint();

    if (minimized())
      minimize(false);
    else if (active())
      minimize(true);
    else
      activate();
  }
  else if (action == "maximize")
  {
    maximize(!maximized());
  }
  else if (action == "fullscreen")
  {
    fullscreen(!fullscreen());
  }
  else if (action == "close")
  {
    close();
  }
  else if (action == "window-menu")
  {
    show_menu(bt);
    return true;
 
 }
  else
  {
    spdlog::warn("Unknown action {}", action);
  }

  drag_start_button = -1;
  return true;
}

bool Task::handle_motion_notify(GdkEventMotion *mn) {
  if (drag_start_button == -1) return false;

  if (button.drag_check_threshold(drag_start_x, drag_start_y, mn->x, mn->y)) {
    /* start drag in addition to other assigned action */
    auto target_list = Gtk::TargetList::create(target_entries);
    auto refptr = Glib::RefPtr<Gtk::TargetList>(target_list);
    auto drag_context =
        button.drag_begin(refptr, Gdk::DragAction::ACTION_MOVE, drag_start_button, (GdkEvent *)mn);
  }

  return false;
}

// HERMES: mostrar la miniatura al entrar en el botón.
// HERMES: mostrar una tarjeta compacta por cada ventana del grupo.
bool Task::handle_preview_enter(GdkEventCrossing *event)
{
    if (preview_hide_timeout_.connected())
        preview_hide_timeout_.disconnect();

    if (!preview_popover_ || !preview_box_)
        return false;

    // Si el popup ya está abierto, el cursor está entrando en su contenido.
    if (preview_popover_->get_visible())
        return false;

    // No iniciar una segunda captura mientras esperamos la primera.
    if (preview_show_timeout_.connected())
        return false;

    // Crear sesiones nuevas para capturar el contenido actual al pasar el cursor.
    tbar_->refresh_capture_previews(app_id_);
    preview_capture_wait_count_ = 0;

    // Esperar a que Wayland entregue los fotogramas antes de construir las tarjetas.
    preview_show_timeout_ = Glib::signal_timeout().connect(
        sigc::mem_fun(*this, &Task::on_preview_capture_timeout),
        50);

    return false;
}

bool Task::on_preview_capture_timeout()
{
    ++preview_capture_wait_count_;

    constexpr unsigned int max_wait_checks = 30;  // 1,5 segundos como máximo.
    const bool ready = tbar_->capture_previews_ready(app_id_);

    if (!ready && preview_capture_wait_count_ < max_wait_checks)
        return true;

    if (!ready)
    {
        spdlog::warn(
            "[HERMES][PREVIEW] Tiempo de espera agotado para las capturas de '{}'",
            app_id_);
    }

    show_preview();
    return false;
}

void Task::show_preview()
{
    if (!preview_popover_ || !preview_box_ || preview_popover_->get_visible())
        return;

    auto old_children = preview_box_->get_children();
    for (auto *child : old_children)
        preview_box_->remove(*child);

    const auto *group = tbar_->group(app_id_);
    std::vector<Task *> windows;

    if (group && !group->empty())
        windows.assign(group->begin(), group->end());
    else
        windows.push_back(this);

    // Resolver cada tarea por su posición entre ventanas equivalentes.
    // Esto evita depender del orden indefinido de capture_states_ (unordered_map).
    std::vector<std::pair<Task *, Glib::RefPtr<Gdk::Pixbuf>>> previews;

    for (Task *window : windows)
    {
        if (!window)
            continue;

        auto pixbuf = tbar_->get_capture_preview(window);

        if (pixbuf)
            previews.emplace_back(window, pixbuf);
    }

    const unsigned int cards = static_cast<unsigned int>(previews.size());
    if (cards == 0)
        return;

    // Ajustar el ancho del popup al monitor y reducir las tarjetas si hace falta.
    GdkRectangle monitor_geometry{};
    gdk_monitor_get_geometry(bar_.output->monitor->gobj(), &monitor_geometry);

    const int monitor_width = monitor_geometry.width > 0 ? monitor_geometry.width : 1280;
    const int max_popup_width = std::max(240, monitor_width * 90 / 100);

    constexpr int max_card_width = 200;
    constexpr int min_card_width = 120;
    constexpr int card_gap = 8;
    constexpr int card_frame = 4;
    constexpr int popup_padding = 12;

    const int count = static_cast<int>(cards);
    const int available_card_width = std::max(
        1,
        max_popup_width - (popup_padding * 2) - card_gap * (count - 1));

    const int card_width = std::max(
        min_card_width,
        std::min(max_card_width, available_card_width / count - card_frame));
    const int card_height = std::max(1, card_width * 9 / 16);

    const int content_width =
        count * (card_width + card_frame) + card_gap * (count - 1);
    const int popup_width = std::min(
        max_popup_width, content_width + popup_padding * 2);

    preview_scroll_->set_size_request(popup_width, -1);

    for (const auto &preview : previews)
    {
        Task *window = preview.first;
        const auto &pixbuf = preview.second;

        const double scale = std::min(
            static_cast<double>(card_width) / pixbuf->get_width(),
            static_cast<double>(card_height) / pixbuf->get_height());

        const int scaled_width = std::max(
            1, static_cast<int>(pixbuf->get_width() * scale));
        const int scaled_height = std::max(
            1, static_cast<int>(pixbuf->get_height() * scale));

        auto thumbnail = pixbuf->scale_simple(
            scaled_width, scaled_height, Gdk::InterpType::INTERP_BILINEAR);

        auto *image = Gtk::make_managed<Gtk::Image>();
        image->set_size_request(card_width, card_height);
        image->set(thumbnail ? thumbnail : pixbuf);

        auto *card_button = Gtk::make_managed<Gtk::Button>();
        card_button->set_relief(Gtk::RELIEF_NONE);
        card_button->set_size_request(card_width + card_frame, card_height + card_frame);
        card_button->set_has_tooltip(false);
        card_button->add(*image);

        // Seleccionar y activar exactamente esa ventana.
        card_button->signal_clicked().connect(
            [this, window]()
            {
                if (preview_hide_timeout_.connected())
                    preview_hide_timeout_.disconnect();

                if (window->minimized())
                    window->minimize(false);

                window->activate();

                if (preview_popover_)
                    preview_popover_->popdown();
            });

        preview_box_->pack_start(*card_button, false, false);
    }

    // Anclar en el borde inferior del botón y preferir siempre POS_BOTTOM.
    GdkRectangle anchor_rect;
    anchor_rect.x = 0;
    anchor_rect.y = std::max(0, button.get_allocated_height() - 1);
    anchor_rect.width = std::max(1, button.get_allocated_width());
    anchor_rect.height = 1;
    gtk_popover_set_pointing_to(preview_popover_->gobj(), &anchor_rect);

    // No limitar el popup a los 50 px de alto de la ventana de Waybar.
    // El anclaje apunta al borde inferior real del botón.
    gtk_popover_set_constrain_to(
        preview_popover_->gobj(), GTK_POPOVER_CONSTRAINT_NONE);

    preview_popover_->show_all();
    preview_popover_->popup();

    // Recalcular la posición preferida después de mostrar y medir el popup.
    gtk_popover_set_position(preview_popover_->gobj(), GTK_POS_BOTTOM);

    spdlog::debug(
        "[HERMES][PREVIEW] Mostrando {} miniaturas de '{}'",
        cards, app_id_);
}

bool Task::handle_preview_leave(GdkEventCrossing *event)
{
    if (preview_show_timeout_.connected())
    {
        preview_show_timeout_.disconnect();
        preview_capture_wait_count_ = 0;
        return false;
    }


 // Ignorar movimientos hacia los elementos internos del popup.
    if (event && event->detail == GDK_NOTIFY_INFERIOR)
        return false;

    if (preview_hide_timeout_.connected())
        preview_hide_timeout_.disconnect();

    preview_hide_timeout_ = Glib::signal_timeout().connect(
        [this]()
        {
            if (preview_popover_ && preview_popover_->get_visible())
                preview_popover_->popdown();
            return false;
        },
        200);

    return false;
}


void Task::handle_drag_data_get(const Glib::RefPtr<Gdk::DragContext> &context,
                                Gtk::SelectionData &selection_data, guint info, guint time) {
  spdlog::debug("drag_data_get");
  void *button_addr = (void *)&this->button;

  selection_data.set("WAYBAR_TOPLEVEL", 32, (const guchar *)&button_addr, sizeof(gpointer));
}

void Task::handle_drag_data_received(const Glib::RefPtr<Gdk::DragContext> &context, int x, int y,
                                     Gtk::SelectionData selection_data, guint info, guint time) {
  spdlog::debug("drag_data_received");
  gpointer handle = *(gpointer *)selection_data.get_data();
  auto dragged_button = (Gtk::Button *)handle;

  if (dragged_button == &this->button) return;

  auto parent_of_dragged = dragged_button->get_parent();
  auto parent_of_dest = this->button.get_parent();

  if (parent_of_dragged != parent_of_dest) return;

  auto box = (Gtk::Box *)parent_of_dragged;

  auto position_prop = box->child_property_position(this->button);
  auto position = position_prop.get_value();

  box->reorder_child(*dragged_button, position);
}

// HERMES: detectar movimiento sobre una aplicación
bool Task::handle_drag_motion(
    const Glib::RefPtr<Gdk::DragContext>& context,
    int x, int y, guint time)
{
    if (!has_uri_list_target(context))
        return false;

    if (!drag_hover_active_)
    {
        drag_hover_active_ = true;
        drag_hover_triggered_ = false;

        spdlog::info(
            "[HERMES][DRAG] Archivo sobre taskbar"
            " | task={} | app_id='{}'",
            id_,
            app_id_);

        drag_hover_timeout_ =
            Glib::signal_timeout().connect(
                sigc::mem_fun(*this, &Task::on_drag_hover_timeout),
                700);
    }

    return false;
}


// HERMES: el cursor abandona el botón
void Task::handle_drag_leave(
    const Glib::RefPtr<Gdk::DragContext>& context,
    guint time)
{
    if (drag_hover_active_)
    {
        spdlog::info(
            "[HERMES][DRAG] Cursor abandona task={}",
            id_);
    }

    drag_hover_active_ = false;
    drag_hover_triggered_ = false;

    if (drag_hover_timeout_.connected())
        drag_hover_timeout_.disconnect();
}


// HERMES: activar después de 700 ms
bool Task::on_drag_hover_timeout()
{
    if (!drag_hover_active_ || drag_hover_triggered_)
        return false;

    drag_hover_triggered_ = true;

    if (!button_visible_ || !button.get_parent())
        return false;

    const auto *tasks = tbar_->group(app_id_);

    if (tasks != nullptr && tasks->size() > 1)
    {
        spdlog::info(
            "[HERMES][DRAG] Grupo detectado"
            " | app_id='{}' | ventanas={}",
            app_id_,
            tasks->size());

        return false;
    }

    if (minimized())
        minimize(false);

    activate();

    spdlog::info(
        "[HERMES][DRAG] Ventana activada"
        " | task={} | app_id='{}'",
        id_,
        app_id_);

    return false;
}

bool Task::operator==(const Task &o) const { return o.id_ == id_; }

bool Task::operator!=(const Task &o) const { return o.id_ != id_; }

void Task::update() {
  bool markup = config_["markup"].isBool() ? config_["markup"].asBool() : false;
  std::string title = title_;
  std::string name = name_;
  std::string app_id = app_id_;
  if (markup) {
    title = Glib::Markup::escape_text(title);
    name = Glib::Markup::escape_text(name);
    app_id = Glib::Markup::escape_text(app_id);
  }
  if (!format_before_.empty()) {
    auto txt =
        fmt::format(fmt::runtime(format_before_), fmt::arg("title", title), fmt::arg("name", name),
                    fmt::arg("app_id", app_id), fmt::arg("state", state_string()),
                    fmt::arg("short_state", state_string(true)));

    txt = waybar::util::rewriteString(txt, config_["rewrite"]);

    if (markup)
      text_before_.set_markup(txt);
    else
      text_before_.set_label(txt);
    text_before_.show();
  }
  if (!format_after_.empty()) {
    auto txt =
        fmt::format(fmt::runtime(format_after_), fmt::arg("title", title), fmt::arg("name", name),
                    fmt::arg("app_id", app_id), fmt::arg("state", state_string()),
                    fmt::arg("short_state", state_string(true)));

    txt = waybar::util::rewriteString(txt, config_["rewrite"]);

    if (markup)
      text_after_.set_markup(txt);
    else
      text_after_.set_label(txt);
    text_after_.show();
  }

  // HERMES: sin tooltip de texto; la vista previa muestra solo miniaturas.
  button.set_has_tooltip(false);
  button.set_tooltip_text("");
}

void Task::maximize(bool set) {
  if (set)
    zwlr_foreign_toplevel_handle_v1_set_maximized(handle_);
  else
    zwlr_foreign_toplevel_handle_v1_unset_maximized(handle_);
}

void Task::minimize(bool set) {
  if (set)
    zwlr_foreign_toplevel_handle_v1_set_minimized(handle_);
  else
    zwlr_foreign_toplevel_handle_v1_unset_minimized(handle_);
}

void Task::activate() { zwlr_foreign_toplevel_handle_v1_activate(handle_, seat_); }

void Task::fullscreen(bool set) {
  if (zwlr_foreign_toplevel_handle_v1_get_version(handle_) <
      ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_SET_FULLSCREEN_SINCE_VERSION) {
    spdlog::warn("Foreign toplevel manager server does not support for set/unset fullscreen.");
    return;
  }

  if (set)
    zwlr_foreign_toplevel_handle_v1_set_fullscreen(handle_, nullptr);
  else
    zwlr_foreign_toplevel_handle_v1_unset_fullscreen(handle_);
}

void Task::close()
{
    zwlr_foreign_toplevel_handle_v1_close(handle_);
}

void Task::show_menu(GdkEventButton *event)
{

    auto menu = Gtk::make_managed<Gtk::Menu>();



const auto *group = tbar_->group(app_id_);


if (group != nullptr && group->size() > 1)
{
    auto info = Gtk::make_managed<Gtk::MenuItem>(
        "Ventanas (" + std::to_string(group->size()) + ")");

    info->set_sensitive(false);
    menu->append(*info);

for (auto *task : *group)
{
    auto item = Gtk::make_managed<Gtk::MenuItem>(task->title());

    auto submenu = Gtk::make_managed<Gtk::Menu>();

    auto activar = Gtk::make_managed<Gtk::MenuItem>("Activar");
    auto minimizar = Gtk::make_managed<Gtk::MenuItem>("Minimizar");
    auto maximizar = Gtk::make_managed<Gtk::MenuItem>("Maximizar");
    auto cerrar = Gtk::make_managed<Gtk::MenuItem>("Cerrar");

    activar->signal_activate().connect([task]()
    {
        task->activate();
    });

    minimizar->signal_activate().connect([task]()
    {
        task->set_minimize_hint();
        task->minimize(!task->minimized());
    });

    maximizar->signal_activate().connect([task]()
    {
        task->activate();
        task->maximize(true);
    });

    cerrar->signal_activate().connect([task]()
    {
        task->close();
    });

    submenu->append(*activar);
    submenu->append(*minimizar);
    submenu->append(*maximizar);
    submenu->append(*cerrar);

    submenu->show_all();

    item->set_submenu(*submenu);

    menu->append(*item);
}

    menu->append(*Gtk::make_managed<Gtk::SeparatorMenuItem>());
}

    auto item_activate = Gtk::make_managed<Gtk::MenuItem>("Activar");
    auto item_minimize = Gtk::make_managed<Gtk::MenuItem>("Minimizar");
    auto item_maximize = Gtk::make_managed<Gtk::MenuItem>("Maximizar");
    auto item_close = Gtk::make_managed<Gtk::MenuItem>("Cerrar");

    item_activate->signal_activate().connect([this]()
    {
        activate();
    });

item_minimize->signal_activate().connect([this]()
{
    const auto *group = tbar_->group(app_id_);

    if (group)
    {
        for (auto *task : *group)
        {
            task->set_minimize_hint();
            task->minimize(true);
        }
    }
    else
    {
        set_minimize_hint();
        minimize(true);
    }
});

item_maximize->signal_activate().connect([this]()
{
    const auto *group = tbar_->group(app_id_);

    if (group)
    {
        for (auto *task : *group)
        {
            task->activate();
            task->maximize(true);
        }
    }
    else
    {
        activate();
        maximize(true);
    }
});

item_close->signal_activate().connect([this]()
{
    const auto *group = tbar_->group(app_id_);

    if (group)
    {
        for (auto *task : *group)
        {
            task->close();
        }
    }
    else
    {
        close();
    }
});

    menu->append(*item_activate);
    menu->append(*item_minimize);
    menu->append(*item_maximize);
    menu->append(*item_close);

    menu->show_all();

    menu->popup_at_pointer(reinterpret_cast<GdkEvent*>(event));
}

/* Taskbar class implementation */


static void capture_list_toplevel(
    void *data,
    struct ext_foreign_toplevel_list_v1 *manager,
    struct ext_foreign_toplevel_handle_v1 *handle)
{
    static_cast<Taskbar *>(data)->handle_capture_toplevel(handle);
}

static void capture_list_finished(
    void *data,
    struct ext_foreign_toplevel_list_v1 *manager)
{
    spdlog::debug("[HERMES][CAPTURE] Toplevel list finished");
}

static const struct ext_foreign_toplevel_list_v1_listener capture_list_listener = {
    .toplevel = capture_list_toplevel,
    .finished = capture_list_finished,
};

static void capture_handle_done(
    void *data,
    struct ext_foreign_toplevel_handle_v1 *handle)
{
}

static void capture_handle_title(
    void *data,
    struct ext_foreign_toplevel_handle_v1 *handle,
    const char *title)
{
    auto *state = static_cast<HermesCaptureState *>(data);
    if (state)
        state->title = title ? title : "";
}

static void capture_handle_app_id(
    void *data,
    struct ext_foreign_toplevel_handle_v1 *handle,
    const char *app_id)
{
    auto *state = static_cast<HermesCaptureState *>(data);
    if (state)
        state->app_id = app_id ? app_id : "";
}

static void capture_handle_identifier(
    void *data,
    struct ext_foreign_toplevel_handle_v1 *handle,
    const char *identifier)
{
}

static void capture_handle_closed(
    void *data,
    struct ext_foreign_toplevel_handle_v1 *handle)
{
    auto *state = static_cast<HermesCaptureState *>(data);
    if (state && state->owner)
        state->owner->handle_capture_closed(handle);
}

static const struct ext_foreign_toplevel_handle_v1_listener capture_handle_listener = {
    .closed = capture_handle_closed,
    .done = capture_handle_done,
    .title = capture_handle_title,
    .app_id = capture_handle_app_id,
    .identifier = capture_handle_identifier,
};

static void handle_global(void *data, struct wl_registry *registry, uint32_t name,
                          const char *interface, uint32_t version) {

if (std::strcmp(interface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0) {
    static_cast<Taskbar *>(data)->register_manager(registry, name, version);
  } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
    static_cast<Taskbar *>(data)->register_seat(registry, name, version);
  } else {
    static_cast<Taskbar *>(data)->register_capture_globals(
        registry, name, interface, version);
  }

}

static void handle_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
  /* Nothing to do here */
}

static const wl_registry_listener registry_listener_impl = {.global = handle_global,
                                                            .global_remove = handle_global_remove};

Taskbar::Taskbar(const std::string &id, const waybar::Bar &bar, const Json::Value &config)
    : waybar::AModule(config, "taskbar", id, false, false),
      bar_(bar),
      box_{bar.orientation, 0},
      manager_{nullptr},
      seat_{nullptr} {
  box_.set_name("taskbar");
  if (!id.empty()) {
    box_.get_style_context()->add_class(id);
  }
  box_.get_style_context()->add_class(MODULE_CLASS);
  box_.get_style_context()->add_class("empty");
  event_box_.add(box_);

  struct wl_display *display = Client::inst()->wl_display;
  struct wl_registry *registry = wl_display_get_registry(display);

  wl_registry_add_listener(registry, &registry_listener_impl, this);
  wl_display_roundtrip(display);

  if (!manager_) {
    spdlog::error("Failed to register as toplevel manager");
    return;
  }
  if (!seat_) {
    spdlog::error("Failed to get wayland seat");
    return;
  }

  /* Get the configured icon theme if specified */
  if (config_["icon-theme"].isArray()) {
    for (auto &c : config_["icon-theme"]) {
      auto it_name = c.asString();

      auto it = Gtk::IconTheme::create();
      it->set_custom_theme(it_name);
      spdlog::debug("Use custom icon theme: {}", it_name);

      icon_themes_.push_back(it);
    }
  } else if (config_["icon-theme"].isString()) {
    auto it_name = config_["icon-theme"].asString();

    auto it = Gtk::IconTheme::create();
    it->set_custom_theme(it_name);
    spdlog::debug("Use custom icon theme: {}", it_name);

    icon_themes_.push_back(it);
  }

  // Load ignore-list
  if (config_["ignore-list"].isArray()) {
    for (auto &app_name : config_["ignore-list"]) {
      ignore_list_.emplace(app_name.asString());
    }
  }

  // Load app_id remappings
  if (config_["app_ids-mapping"].isObject()) {
    const Json::Value &mapping = config_["app_ids-mapping"];
    const std::vector<std::string> app_ids = config_["app_ids-mapping"].getMemberNames();
    for (auto &app_id : app_ids) {
      app_ids_replace_map_.emplace(app_id, mapping[app_id].asString());
    }
  }

  icon_themes_.push_back(Gtk::IconTheme::get_default());

  for (auto &t : tasks_) {
    t->handle_app_id(t->app_id().c_str());
  }
}

Taskbar::~Taskbar() {
  struct wl_display *display = Client::inst()->wl_display;

  if (ext_toplevel_manager_) {
    ext_foreign_toplevel_list_v1_stop(ext_toplevel_manager_);
    wl_display_roundtrip(display);
  }

  for (auto &entry : capture_states_) {
    entry.second.reset();
    ext_foreign_toplevel_handle_v1_destroy(entry.first);
  }
  capture_states_.clear();
  capture_order_.clear();

  if (ext_toplevel_manager_) {
    ext_foreign_toplevel_list_v1_destroy(ext_toplevel_manager_);
    ext_toplevel_manager_ = nullptr;
  }

  if (capture_source_manager_) {
    ext_foreign_toplevel_image_capture_source_manager_v1_destroy(capture_source_manager_);
    capture_source_manager_ = nullptr;
  }

  if (capture_manager_) {
    ext_image_copy_capture_manager_v1_destroy(capture_manager_);
    capture_manager_ = nullptr;
  }

  if (shm_) {
    wl_shm_destroy(shm_);
    shm_ = nullptr;
  }

  if (manager_) {
    /*
     * Send stop request and wait for the finished event.
     */
    zwlr_foreign_toplevel_manager_v1_stop(manager_);
    wl_display_roundtrip(display);

    if (manager_) {
      spdlog::warn("Foreign toplevel manager destroyed before .finished event");
      zwlr_foreign_toplevel_manager_v1_destroy(manager_);
      manager_ = nullptr;
    }
  }
}

void Taskbar::update() {
  for (auto &t : tasks_) {
    t->update();
  }

  if (config_["sort-by-app-id"].asBool()) {
    std::stable_sort(tasks_.begin(), tasks_.end(),
                     [](const std::unique_ptr<Task> &a, const std::unique_ptr<Task> &b) {
                       return a->app_id() < b->app_id();
                     });

    for (unsigned long i = 0; i < tasks_.size(); i++) {
      move_button(tasks_[i]->button, i);
    }
  }

  AModule::update();
}

static void tm_handle_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *manager,
                               struct zwlr_foreign_toplevel_handle_v1 *tl_handle) {
  return static_cast<Taskbar *>(data)->handle_toplevel_create(tl_handle);
}

static void tm_handle_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *manager) {
  return static_cast<Taskbar *>(data)->handle_finished();
}

static const struct zwlr_foreign_toplevel_manager_v1_listener toplevel_manager_impl = {
    .toplevel = tm_handle_toplevel,
    .finished = tm_handle_finished,
};

void Taskbar::register_manager(struct wl_registry *registry, uint32_t name, uint32_t version) {
  if (manager_) {
    spdlog::warn("Register foreign toplevel manager again although already existing!");
    return;
  }
  if (version < ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_SET_FULLSCREEN_SINCE_VERSION) {
    spdlog::warn(
        "Foreign toplevel manager server does not have the appropriate version."
        " To be able to use all features, you need at least version 2, but server is version {}",
        version);
  }

  // limit version to a highest supported by the client protocol file
  version = std::min<uint32_t>(version, zwlr_foreign_toplevel_manager_v1_interface.version);

  manager_ = static_cast<struct zwlr_foreign_toplevel_manager_v1 *>(
      wl_registry_bind(registry, name, &zwlr_foreign_toplevel_manager_v1_interface, version));

  if (manager_)
    zwlr_foreign_toplevel_manager_v1_add_listener(manager_, &toplevel_manager_impl, this);
  else
    spdlog::debug("Failed to register manager");
}

void Taskbar::register_seat(struct wl_registry *registry, uint32_t name, uint32_t version) {
  if (seat_) {
    spdlog::warn("Register seat again although already existing!");
    return;
  }
  version = std::min<uint32_t>(version, wl_seat_interface.version);

  seat_ = static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, version));
}

// HERMES: registrar protocolos de captura.

void Taskbar::register_capture_globals(
    struct wl_registry *registry,
    uint32_t name,
    const char *interface,
    uint32_t version)
{
    if (std::strcmp(interface, ext_foreign_toplevel_list_v1_interface.name) == 0)
    {
        version = std::min<uint32_t>(
            version, ext_foreign_toplevel_list_v1_interface.version);

        ext_toplevel_manager_ =
            static_cast<ext_foreign_toplevel_list_v1 *>(
                wl_registry_bind(
                    registry, name,
                    &ext_foreign_toplevel_list_v1_interface,
                    version));

        if (ext_toplevel_manager_)
        {
            ext_foreign_toplevel_list_v1_add_listener(
                ext_toplevel_manager_,
                &capture_list_listener,
                this);

            spdlog::info("[HERMES][CAPTURE] Toplevel list registered");
        }
    }
    else if (std::strcmp(
        interface,
        ext_foreign_toplevel_image_capture_source_manager_v1_interface.name) == 0)
    {
        version = std::min<uint32_t>(
            version,
            ext_foreign_toplevel_image_capture_source_manager_v1_interface.version);

        capture_source_manager_ =
            static_cast<ext_foreign_toplevel_image_capture_source_manager_v1 *>(
                wl_registry_bind(
                    registry, name,
                    &ext_foreign_toplevel_image_capture_source_manager_v1_interface,
                    version));

        spdlog::info("[HERMES][CAPTURE] Capture source manager registered");
    }
    else if (std::strcmp(
        interface, ext_image_copy_capture_manager_v1_interface.name) == 0)
    {
        version = std::min<uint32_t>(
            version, ext_image_copy_capture_manager_v1_interface.version);

        capture_manager_ =
            static_cast<ext_image_copy_capture_manager_v1 *>(
                wl_registry_bind(
                    registry, name,
                    &ext_image_copy_capture_manager_v1_interface,
                    version));

        spdlog::info("[HERMES][CAPTURE] Image copy manager registered");
    }
    else if (std::strcmp(interface, wl_shm_interface.name) == 0)
    {
        version = std::min<uint32_t>(version, wl_shm_interface.version);

        shm_ = static_cast<wl_shm *>(
            wl_registry_bind(
                registry, name, &wl_shm_interface, version));

        spdlog::info("[HERMES][CAPTURE] Shared memory registered");
    }
}

void Taskbar::handle_capture_toplevel(
    struct ext_foreign_toplevel_handle_v1 *handle)
{
    if (!handle || capture_states_.count(handle))
        return;

    auto capture = std::make_unique<HermesCaptureState>();
    capture->owner = this;
    capture->shm = shm_;

    auto *state = capture.get();
    capture_states_.emplace(handle, std::move(capture));
    capture_order_.push_back(handle);

    ext_foreign_toplevel_handle_v1_add_listener(
        handle, &capture_handle_listener, state);

    if (!capture_source_manager_ || !capture_manager_ || !shm_)
    {
        spdlog::warn("[HERMES][CAPTURE] Faltan protocolos para capturar esta ventana");
        return;
    }

    state->source =
        ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
            capture_source_manager_, handle);

    if (!state->source)
    {
        spdlog::warn("[HERMES][CAPTURE] No se pudo crear la fuente de imagen");
        return;
    }

    // La fuente queda preparada, pero la sesión se crea solo cuando el usuario
    // pasa el cursor por el icono de esta aplicación.
    spdlog::debug("[HERMES][CAPTURE] Fuente preparada para ventana {}",
                  static_cast<void *>(handle));
}

void Taskbar::handle_capture_closed(
    struct ext_foreign_toplevel_handle_v1 *handle)
{
    if (!handle)
        return;

    capture_states_.erase(handle);
    capture_order_.erase(
        std::remove(capture_order_.begin(), capture_order_.end(), handle),
        capture_order_.end());
    ext_foreign_toplevel_handle_v1_destroy(handle);

    spdlog::debug("[HERMES][CAPTURE] Toplevel cerrado y recursos liberados");
}

Glib::RefPtr<Gdk::Pixbuf> Taskbar::get_capture_preview(Task *task) const
{
    if (!task)
        return {};

    // Wayfire creates both foreign-toplevel handles from the same view_mapped
    // events. Pair duplicate app_id/title entries by occurrence in the task
    // list and the ext-toplevel arrival order, never by hash-map iteration.
    std::size_t exact_occurrence = 0;
    for (const auto &candidate : tasks_)
    {
        if (candidate.get() == task)
            break;
        if (candidate && candidate->app_id() == task->app_id() &&
            candidate->title() == task->title())
            ++exact_occurrence;
    }

    const auto same_title_tasks = std::count_if(
        tasks_.begin(), tasks_.end(),
        [task](const TaskPtr &candidate)
        {
            return candidate && candidate->title() == task->title();
        });

    std::vector<const HermesCaptureState *> exact_matches;
    std::vector<const HermesCaptureState *> title_matches;

    for (auto *handle : capture_order_)
    {
        const auto it = capture_states_.find(handle);
        if (it == capture_states_.end())
            continue;

        const auto *state = it->second.get();
        if (!state || state->title != task->title())
            continue;

        title_matches.push_back(state);

        // Apply the same app_id replacement configured for Task objects.
        std::string capture_app_id = state->app_id;
        const auto replacement = app_ids_replace_map_.find(capture_app_id);
        if (replacement != app_ids_replace_map_.end())
            capture_app_id = replacement->second;

        if (capture_app_id == task->app_id())
            exact_matches.push_back(state);
    }

    // Keep failed captures in the ordered list as placeholders, so one failed
    // frame cannot shift the next terminal's thumbnail onto the wrong task.
    if (exact_occurrence < exact_matches.size())
        return exact_matches[exact_occurrence]->pixbuf;

    // Title-only matching is allowed only for a single unambiguous window.
    // Duplicate titles without a matching app_id must not be guessed.
    if (same_title_tasks == 1 && title_matches.size() == 1)
        return title_matches.front()->pixbuf;

    return {};
}


// HERMES: iniciar una sesión nueva para capturar el contenido en el momento del hover.
void Taskbar::refresh_capture_previews(const std::string &app_id)
{
    std::unordered_set<std::string> titles;
    if (const auto *tasks = group(app_id))
    {
        for (const auto *task : *tasks)
        {
            if (task)
                titles.insert(task->title());
        }
    }

    unsigned int requested = 0;
    for (auto &entry : capture_states_)
    {
        auto *state = entry.second.get();
        if (!state)
            continue;

        const bool belongs_to_group =
            (!app_id.empty() && state->app_id == app_id) ||
            titles.count(state->title) != 0;
        if (!belongs_to_group)
            continue;

        if (!state->source || !capture_manager_)
        {
            state->captured = true;
            continue;
        }

        // Abandonar cualquier captura anterior y liberar su búfer.
        if (state->frame)
        {
            ext_image_copy_capture_frame_v1_destroy(state->frame);
            state->frame = nullptr;
        }

        if (state->session)
        {
            ext_image_copy_capture_session_v1_destroy(state->session);
            state->session = nullptr;
        }

        if (state->buffer)
        {
            wl_buffer_destroy(state->buffer);
            state->buffer = nullptr;
        }

        if (state->shm_data && state->shm_data != MAP_FAILED)
        {
            munmap(state->shm_data, state->shm_size);
            state->shm_data = nullptr;
            state->shm_size = 0;
        }

        state->width = 0;
        state->height = 0;
        state->format = 0;
        state->have_size = false;
        state->have_format = false;
        state->captured = false;
        state->pixbuf = {};
        state->shm_formats.clear();

        // La primera captura de una sesión nueva se entrega sin esperar otro cambio visual.
        state->session = ext_image_copy_capture_manager_v1_create_session(
            capture_manager_, state->source, 0);

        if (!state->session)
        {
            spdlog::warn(
                "[HERMES][CAPTURE] No se pudo renovar la sesión de '{}'",
                state->title);
            state->captured = true;
            continue;
        }

        ext_image_copy_capture_session_v1_add_listener(
            state->session, &hermes_capture_session_listener, state);
        ++requested;
    }

    spdlog::debug(
        "[HERMES][CAPTURE] Solicitadas {} capturas nuevas para '{}'",
        requested, app_id);
}

// HERMES: comprobar si todas las ventanas conocidas del grupo ya tienen una captura nueva.
bool Taskbar::capture_previews_ready(const std::string &app_id) const
{
    std::unordered_set<std::string> titles;
    if (const auto *tasks = group(app_id))
    {
        for (const auto *task : *tasks)
        {
            if (task)
                titles.insert(task->title());
        }
    }

    for (const auto &entry : capture_states_)
    {
        const auto *state = entry.second.get();
        if (!state)
            continue;

        const bool belongs_to_group =
            (!app_id.empty() && state->app_id == app_id) ||
            titles.count(state->title) != 0;
        if (belongs_to_group && !state->captured)
            return false;
    }

    return true;
}


void Taskbar::handle_toplevel_create(struct zwlr_foreign_toplevel_handle_v1 *tl_handle) {
  tasks_.push_back(std::make_unique<Task>(bar_, config_, this, tl_handle, seat_));
}

void Taskbar::handle_finished() {
  zwlr_foreign_toplevel_manager_v1_destroy(manager_);
  manager_ = nullptr;
}

void Taskbar::add_button(Gtk::Button &bt) {

spdlog::info("[HERMES][ADD_BUTTON]");

  box_.pack_start(bt, false, false);
  box_.get_style_context()->remove_class("empty");
}

void Taskbar::move_button(Gtk::Button &bt, int pos) { box_.reorder_child(bt, pos); }

void Taskbar::remove_button(Gtk::Button &bt) {

spdlog::info("[HERMES][REMOVE_BUTTON]");

  box_.remove(bt);
  if (box_.get_children().empty()) {
    box_.get_style_context()->add_class("empty");
  }
}

void Taskbar::remove_task(uint32_t id) {

  spdlog::info(
      "[HERMES][REMOVE_TASK] id={} tareas_antes={}",
      id,
      tasks_.size());


  auto it = std::find_if(std::begin(tasks_), std::end(tasks_),
                         [id](const TaskPtr &p) { return p->id() == id; });

  if (it == std::end(tasks_)) {
    spdlog::warn("Can't find task with id {}", id);
    return;
  }

  tasks_.erase(it);
}

bool Taskbar::show_output(struct wl_output *output) const {
  return output == gdk_wayland_monitor_get_wl_output(bar_.output->monitor->gobj());
}

bool Taskbar::all_outputs() const {
  return config_["all-outputs"].isBool() && config_["all-outputs"].asBool();
}

const std::vector<Glib::RefPtr<Gtk::IconTheme>> &Taskbar::icon_themes() const {
  return icon_themes_;
}

bool Taskbar::has_visible_app(const std::string &app_id,
                              const Task *except) const {
  for (const auto &task : tasks_) {
    if (task.get() == except)
      continue;

    if (task->app_id() == app_id && task->visible())
      return true;
  }

  return false;
}

void Taskbar::add_to_group(Task *task)
{
    if (!task)
        return;

    auto &group = groups_[task->app_id()];
    if (std::find(group.begin(), group.end(), task) == group.end())
        group.push_back(task);

    spdlog::info(
        "[HERMES][ADD_TO_GROUP] refrescando '{}'",
        task->app_id());

    refresh_group(task->app_id());
}

void Taskbar::remove_from_group(Task *task)
{
    if (!task)
        return;

    // Search by pointer instead of task->app_id(): the app_id can be updated
    // before the old group membership is removed.
    std::vector<std::string> groups_to_refresh;

    for (auto it = groups_.begin(); it != groups_.end();)
    {
        auto &group = it->second;
        const auto old_size = group.size();

        group.erase(std::remove(group.begin(), group.end(), task), group.end());

        if (group.size() == old_size)
        {
            ++it;
            continue;
        }

        const std::string app_id = it->first;
        if (group.empty())
        {
            it = groups_.erase(it);
        }
        else
        {
            groups_to_refresh.push_back(app_id);
            ++it;
        }
    }

    for (const auto &app_id : groups_to_refresh)
        refresh_group(app_id);
}

void Taskbar::refresh_group(const std::string &app_id)
{
    const auto *group = this->group(app_id);

    if (group == nullptr)
        return;

    bool first = true;

    for (Task *task : *group)
    {
        if (!task->visible())
            continue;

        if (first)
        {
            if (!task->button.get_parent())
            {
                spdlog::info("[HERMES][REFRESH] mostrar {}", task->id());
                add_button(task->button);
                task->button.show();
            }

            first = false;
        }
        else
        {
            if (task->button.get_parent())
            {
                spdlog::info("[HERMES][REFRESH] ocultar {}", task->id());
                remove_button(task->button);
            }
        }
    }
}

const std::vector<Task *> *Taskbar::group(const std::string &app_id) const
{



  auto it = groups_.find(app_id);

  if (it == groups_.end())
  {
    return nullptr;
  }


  return &it->second;
}

const std::unordered_set<std::string> &Taskbar::ignore_list() const {
  return ignore_list_;
}

const std::map<std::string, std::string> &Taskbar::app_ids_replace_map() const {
  return app_ids_replace_map_;
}

} /* namespace waybar::modules::wlr */
