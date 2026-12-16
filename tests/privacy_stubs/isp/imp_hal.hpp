// Host stand-in for the IMP OSD/encoder calls VideoPrivacyControl.cpp makes,
// for tests/test_privacy_cover.cpp only. It models what the hardware shows:
// every region that is created, registered to a group and set to show is
// drawn into that group's frames, whatever handle the caller kept.
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <utility>

typedef int IMPRgnHandle;
#define INVHANDLE (-1)

enum IMPOsdRgnType { OSD_REG_INV = 0, OSD_REG_COVER = 3 };
enum IMPPixelFormat { PIX_FMT_BGRA = 1 };

struct IMPPoint {
  int x;
  int y;
};
struct IMPRect {
  IMPPoint p0;
  IMPPoint p1;
};
struct IMPOSDCoverData {
  uint32_t color;
};
struct IMPOSDRgnAttr {
  IMPOsdRgnType type;
  IMPRect rect;
  IMPPixelFormat fmt;
  struct {
    IMPOSDCoverData coverData;
  } data;
};
struct IMPOSDGrpRgnAttr {
  int show;
  int layer;
};

namespace fake_osd {
inline int next_handle = 0;
inline std::set<int> created;                           // live regions
inline std::map<std::pair<int, int>, int> registered;   // (handle, grp) -> show

inline void reset() {
  next_handle = 0;
  created.clear();
  registered.clear();
}

// Regions the encoder group would draw into its frames.
inline int shown_on(int grp) {
  int n = 0;
  for (const auto &r : registered)
    if (r.first.second == grp && r.second && created.count(r.first.first))
      ++n;
  return n;
}
} // namespace fake_osd

inline IMPRgnHandle IMP_OSD_CreateRgn(IMPOSDRgnAttr *) {
  int h = fake_osd::next_handle++;
  fake_osd::created.insert(h);
  return h;
}
inline int IMP_OSD_RegisterRgn(IMPRgnHandle h, int grp,
                               IMPOSDGrpRgnAttr *attr) {
  if (!fake_osd::created.count(h))
    return -1;
  fake_osd::registered[{h, grp}] = attr ? attr->show : 0;
  return 0;
}
inline int IMP_OSD_SetGrpRgnAttr(IMPRgnHandle h, int grp,
                                 IMPOSDGrpRgnAttr *attr) {
  auto it = fake_osd::registered.find({h, grp});
  if (it == fake_osd::registered.end())
    return -1;
  it->second = attr->show;
  return 0;
}
inline int IMP_OSD_ShowRgn(IMPRgnHandle h, int grp, int show) {
  auto it = fake_osd::registered.find({h, grp});
  if (it == fake_osd::registered.end())
    return -1;
  it->second = show;
  return 0;
}
inline int IMP_OSD_UnRegisterRgn(IMPRgnHandle h, int grp) {
  return fake_osd::registered.erase({h, grp}) ? 0 : -1;
}
inline int IMP_OSD_DestroyRgn(IMPRgnHandle h) {
  return fake_osd::created.erase(h) ? 0 : -1;
}
inline int IMP_OSD_Start(int) { return 0; }
inline int IMP_Encoder_RequestIDR(int) { return 0; }

namespace hal {
namespace osd {
inline uint32_t black_cover_color() { return 0; }
} // namespace osd
} // namespace hal
