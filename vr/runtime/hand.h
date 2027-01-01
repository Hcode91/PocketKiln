// A pair of hands with fingers, for games that are played without controllers: 26 joints each, as OpenXR names them
// (XR_EXT_hand_tracking), bent between open and pinching so that thumb and forefinger really meet.
#pragma once
#include "controls.h"

namespace vr {

enum Joint { PALM = 0, WRIST = 1, THUMB = 2, INDEX = 6, MIDDLE = 11, RING = 16, LITTLE = 21, JOINTS = 26 };   // each finger's first joint; the thumb has 4, the others 5

struct Fingers { Pose at[JOINTS]; };                  // from the wrist: -Z along the fingers, +Y out of the back of the hand

/** The hand with its fingers bent: pinch 0 is open, 1 is thumb and forefinger together. */
Fingers bend(int hand, float pinch);
/** The middle between the tips of thumb and forefinger, from the wrist: where the hand takes hold. */
V3 pinchPoint(int hand, float pinch);
extern const float RADIUS[JOINTS];
int parentOf(int joint);

}
