// Part of runtime.cpp: bare hands (XR_EXT_hand_tracking and what Meta adds to it) and the room seen through the headset
// (XR_FB_passthrough, here a plain dark background). Offered to games that are played with bare hands only.

const char *const BARE_EXTENSIONS[] = {
    XR_EXT_HAND_TRACKING_EXTENSION_NAME, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME, XR_FB_HAND_TRACKING_CAPSULES_EXTENSION_NAME,
    XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME, XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME, XR_FB_PASSTHROUGH_EXTENSION_NAME,
    XR_META_HEADSET_ID_EXTENSION_NAME,                   // such games ask which headset it is, and only start on one they know
};
struct HandTracker { int hand; };
struct Passing { int what; bool on; };                   // what: 0 the room, 1 a layer of it, 2 a shape it is seen through
std::atomic<bool> passing{false};

/** Joint j of a hand, in the room. */
Pose jointPose(const Bare &h, const Fingers &f, int j) { return h.wrist * f.at[j]; }

XR CreateHandTrackerEXT(XrSession, const XrHandTrackerCreateInfoEXT *i, XrHandTrackerEXT *out) {
    HOLD; NEED(session);
    if (i->handJointSet != XR_HAND_JOINT_SET_DEFAULT_EXT) return XR_ERROR_FEATURE_UNSUPPORTED;
    LOG("the game follows the %s hand", i->hand == XR_HAND_LEFT_EXT ? "left" : "right");
    *out = (XrHandTrackerEXT) new HandTracker{i->hand == XR_HAND_LEFT_EXT ? 0 : 1}; return XR_SUCCESS;
}
XR DestroyHandTrackerEXT(XrHandTrackerEXT t) { delete (HandTracker *)t; return XR_SUCCESS; }
XR LocateHandJointsEXT(XrHandTrackerEXT t, const XrHandJointsLocateInfoEXT *i, XrHandJointLocationsEXT *l) {
    HOLD; NEED(t && i->baseSpace && session);
    if (l->jointCount < JOINTS) return XR_ERROR_VALIDATION_FAILURE;
    int h = ((HandTracker *)t)->hand; const Bare &now = frame.bareHand[h], &was = before.bare ? before.bareHand[h] : now;
    bool ok = true; Pose base = spacePose(*(Space *)i->baseSpace, ok, frame), back = inverse(base);
    Fingers f = bend(h, now.pinch), g = bend(h, was.pinch);
    l->isActive = frame.bare ? XR_TRUE : XR_FALSE;
    for (int j = 0; j < JOINTS; ++j) {
        auto &o = l->jointLocations[j];
        o.pose = to(back * jointPose(now, f, j)); o.radius = RADIUS[j];
        o.locationFlags = !frame.bare ? 0 : XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    }
    for (auto *n = (XrBaseOutStructure *)l->next; n; n = n->next) switch ((int)n->type) {
        case XR_TYPE_HAND_JOINT_VELOCITIES_EXT: {
            auto *v = (XrHandJointVelocitiesEXT *)n;
            for (uint32_t j = 0; j < v->jointCount && j < JOINTS; ++j) {
                V3 s = rot(conj(base.q), (jointPose(now, f, j).p - jointPose(was, g, j).p) * rate);
                v->jointVelocities[j] = {XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT, {s.x, s.y, s.z}, {0, 0, 0}};
            }
            break;
        }
        case XR_TYPE_HAND_TRACKING_AIM_STATE_FB: {
            auto *a = (XrHandTrackingAimStateFB *)n;
            a->status = !frame.bare ? 0 : XR_HAND_TRACKING_AIM_COMPUTED_BIT_FB | (now.pointing ? XR_HAND_TRACKING_AIM_VALID_BIT_FB : 0) | (now.pinch > .9f ? XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB : 0)
                | (h ? XR_HAND_TRACKING_AIM_DOMINANT_HAND_BIT_FB : 0) | (now.menu ? XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB : 0);
            a->aimPose = to(back * (now.pointing ? now.ray : now.wrist));
            a->pinchStrengthIndex = now.pinch; a->pinchStrengthMiddle = a->pinchStrengthRing = a->pinchStrengthLittle = 0;
            break;
        }
        case XR_TYPE_HAND_TRACKING_SCALE_FB: { auto *s = (XrHandTrackingScaleFB *)n; s->sensorOutput = s->currentOutput = 1; break; }
        case XR_TYPE_HAND_TRACKING_CAPSULES_STATE_FB: {
            auto *c = (XrHandTrackingCapsulesStateFB *)n; int k = 0;
            for (int j = THUMB; j < JOINTS && k < XR_HAND_TRACKING_CAPSULE_COUNT_FB; ++j) {
                int p = parentOf(j); if (p == WRIST && j != INDEX && j != LITTLE) continue;
                XrPosef x = to(back * jointPose(now, f, p)), y = to(back * jointPose(now, f, j));
                c->capsules[k++] = {{x.position, y.position}, RADIUS[j], (XrHandJointEXT)p};
            }
            for (; k && k < XR_HAND_TRACKING_CAPSULE_COUNT_FB; ++k) c->capsules[k] = c->capsules[0];
            break;
        }
        case XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT: { auto *d = (XrHandTrackingDataSourceStateEXT *)n; d->isActive = frame.bare; d->dataSource = XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT; break; }
    }
    return XR_SUCCESS;
}

/** The shape of a hand: a tube along every bone, with a round end. Simple, but it bends where the fingers do. */
struct HandMesh { std::vector<XrVector3f> at, normal; std::vector<XrVector2f> uv; std::vector<XrVector4sFB> bones; std::vector<XrVector4f> weights; std::vector<int16_t> index; };
const HandMesh &meshOf(int hand) {
    static HandMesh all[2];
    HandMesh &m = all[hand];
    if (!m.at.empty()) return m;
    Fingers f = bend(hand, 0);
    constexpr int N = 10;
    for (int j = WRIST + 1; j < JOINTS; ++j) {
        int p = parentOf(j);
        V3 a = f.at[p].p, b = f.at[j].p, d = norm(b - a), x = norm(cross(d, std::fabs(d.y) > .9f ? V3{1, 0, 0} : V3{0, 1, 0})), y = cross(x, d);
        bool tip = j == THUMB + 3 || (j >= INDEX && (j - INDEX) % 5 == 4);
        struct Ring { float along, size; int bone; } rings[] = {{0, 1, 0}, {.5f, 1, 0}, {1, 1, 1}, {1, .75f, 1}, {1, 0, 1}};
        int from = m.at.size();
        for (int r = 0; r < 5; ++r) for (int k = 0; k <= N; ++k) {
            float t = k * 2 * 3.14159265f / N, w = (RADIUS[p] + (RADIUS[j] - RADIUS[p]) * rings[r].along) * rings[r].size, out = tip ? r == 3 ? .6f : r == 4 ? .95f : 0 : 0;
            V3 n = x * std::cos(t) + y * std::sin(t), q = a + (b - a) * rings[r].along + n * w + d * (out * RADIUS[j]);
            if (r > 2) n = norm(n * rings[r].size + d);
            m.at.push_back({q.x, q.y, q.z}); m.normal.push_back({n.x, n.y, n.z}); m.uv.push_back({(float)k / N, rings[r].along});
            m.bones.push_back({(int16_t)(rings[r].bone ? j : p), 0, 0, 0}); m.weights.push_back({1, 0, 0, 0});
        }
        for (int r = 0; r < 4; ++r) for (int k = 0; k < N; ++k) {
            int16_t q = from + r * (N + 1) + k, s = q + N + 1;
            for (int16_t v : {q, int16_t(q + 1), s, int16_t(q + 1), int16_t(s + 1), s}) m.index.push_back(v);
        }
    }
    return m;
}
XR GetHandMeshFB(XrHandTrackerEXT t, XrHandTrackingMeshFB *o) {
    NEED(t); int h = ((HandTracker *)t)->hand; const HandMesh &m = meshOf(h); Fingers f = bend(h, 0);
    o->jointCountOutput = JOINTS; o->vertexCountOutput = m.at.size(); o->indexCountOutput = m.index.size();
    if (!o->jointCapacityInput && !o->vertexCapacityInput && !o->indexCapacityInput) return XR_SUCCESS;
    if (o->jointCapacityInput < JOINTS || o->vertexCapacityInput < m.at.size() || o->indexCapacityInput < m.index.size()) return XR_ERROR_SIZE_INSUFFICIENT;
    for (int j = 0; j < JOINTS; ++j) { o->jointBindPoses[j] = to(f.at[j]); o->jointRadii[j] = RADIUS[j]; o->jointParents[j] = (XrHandJointEXT)(parentOf(j) < 0 ? (int)XR_HAND_JOINT_WRIST_EXT : parentOf(j)); }
    std::copy(m.at.begin(), m.at.end(), o->vertexPositions); std::copy(m.normal.begin(), m.normal.end(), o->vertexNormals); std::copy(m.uv.begin(), m.uv.end(), o->vertexUVs);
    std::copy(m.bones.begin(), m.bones.end(), o->vertexBlendIndices); std::copy(m.weights.begin(), m.weights.end(), o->vertexBlendWeights); std::copy(m.index.begin(), m.index.end(), o->indices);
    return XR_SUCCESS;
}

XR CreatePassthroughFB(XrSession, const XrPassthroughCreateInfoFB *i, XrPassthroughFB *o) { *o = (XrPassthroughFB) new Passing{0, (i->flags & XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB) != 0}; LOG("the game shows the room behind it"); return XR_SUCCESS; }
XR DestroyPassthroughFB(XrPassthroughFB p) { delete (Passing *)p; return XR_SUCCESS; }
XR PassthroughStartFB(XrPassthroughFB p) { NEED(p); ((Passing *)p)->on = true; return XR_SUCCESS; }
XR PassthroughPauseFB(XrPassthroughFB p) { NEED(p); ((Passing *)p)->on = false; return XR_SUCCESS; }
XR CreatePassthroughLayerFB(XrSession, const XrPassthroughLayerCreateInfoFB *i, XrPassthroughLayerFB *o) { *o = (XrPassthroughLayerFB) new Passing{1, (i->flags & XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB) != 0}; return XR_SUCCESS; }
XR DestroyPassthroughLayerFB(XrPassthroughLayerFB p) { delete (Passing *)p; return XR_SUCCESS; }
XR PassthroughLayerPauseFB(XrPassthroughLayerFB p) { NEED(p); ((Passing *)p)->on = false; return XR_SUCCESS; }
XR PassthroughLayerResumeFB(XrPassthroughLayerFB p) { NEED(p); ((Passing *)p)->on = true; return XR_SUCCESS; }
XR PassthroughLayerSetStyleFB(XrPassthroughLayerFB p, const XrPassthroughStyleFB *) { NEED(p); return XR_SUCCESS; }
XR CreateGeometryInstanceFB(XrSession, const XrGeometryInstanceCreateInfoFB *, XrGeometryInstanceFB *o) { *o = (XrGeometryInstanceFB) new Passing{2, true}; return XR_SUCCESS; }
XR DestroyGeometryInstanceFB(XrGeometryInstanceFB p) { delete (Passing *)p; return XR_SUCCESS; }
XR GeometryInstanceSetTransformFB(XrGeometryInstanceFB, const XrGeometryInstanceTransformFB *) { return XR_SUCCESS; }
