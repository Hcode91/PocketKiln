// PocketKiln: no EDID parsing (libdisplay-info isn't built); displays report no colorimetry, so DXVK uses its defaults.
#include "wsi_edid.h"

namespace dxvk::wsi {
  std::optional<WsiDisplayMetadata> parseColorimetryInfo(const WsiEdidData&) { return std::nullopt; }
}
