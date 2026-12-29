#ifndef NDNSF_UAV_GTK_RUNTIME_HPP
#define NDNSF_UAV_GTK_RUNTIME_HPP

#include <fontconfig/fontconfig.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-fontmap.h>

namespace ndnsf::examples::uav {

/**
 * Called by the process owner on the GUI thread, after all GTK and image
 * clients have drained. No GTK/Pango/Fontconfig operation may follow success.
 * A retained font map must be released before another attempt.
 */
inline bool
finishUavGtkRuntime()
{
  for (unsigned i = 0; i < 64 && g_main_context_pending(nullptr); ++i) {
    g_main_context_iteration(nullptr, false);
  }
  if (g_main_context_pending(nullptr)) {
    return false;
  }
  auto* fontMap = pango_cairo_font_map_get_default();
  GWeakRef owner;
  g_weak_ref_init(&owner, G_OBJECT(fontMap));
  const bool usesFontconfig = PANGO_IS_FC_FONT_MAP(fontMap);
  if (usesFontconfig) {
    pango_fc_font_map_cache_clear(PANGO_FC_FONT_MAP(fontMap));
  }
  pango_cairo_font_map_set_default(nullptr);
  auto* remaining = g_weak_ref_get(&owner);
  g_weak_ref_clear(&owner);
  if (remaining) {
    // A retry must check this same map, not a freshly created default.
    pango_cairo_font_map_set_default(PANGO_CAIRO_FONT_MAP(remaining));
    g_object_unref(remaining);
    return false;
  }
  // PangoFc and GTK's Glycin image loader each call FcInit. Fontconfig
  // 2.17+ counts these separately. FcFini on an already empty configuration
  // is a no-op (e.g. no image loaded). Never drain unrelated clients in a loop.
  if (usesFontconfig) {
    FcFini();
  }
  FcFini();
  return true;
}

} // namespace ndnsf::examples::uav

#endif // NDNSF_UAV_GTK_RUNTIME_HPP
