/**
 * @file    engine/visibility.cpp
 * @brief   See visibility.h.
 *
 * Both features come from the castle town's main street (2026-11-15, 1.3.6):
 * ~4,300 draws a frame, the Draw Thread's render 35-45 ms and the GPU
 * 46-49 ms. 61-68 % of the characters' ~1,500 main-pass draws shade no pixel
 * (hidden behind buildings and each other), and the sun shadow pass is another
 * 550-1,650 draws.
 *
 * bd_occlusion_skip. Per object (bdCameraRender) and view: a rectangle around
 * the object's bounds, at the depth of their nearest point, is tested against
 * the depth buffer its draws went to, just before the game leaves that target
 * (then everything the pass draws is in it; gpu/occlusion_proxy.cpp). When the last two answers were "no fragment
 * passed", the newest is at most 3 frames old, and since that test the camera
 * moved and turned less than the margins the rectangle was built with, the
 * object's nodes that still lie inside the tested bounds are not drawn. The
 * bounds are tested every frame, hidden or not, so an object comes back as
 * soon as an answer says so. What the margins do not cover: something close to
 * the camera uncovering an object faster than they allow (the object then
 * appears one or two frames late). Shadow passes are never touched.
 *
 * bd_shadow_cull_unseen. A sun shadow caster's shadow lies along the light's
 * direction from the caster, so on the plane across the light it can only
 * matter inside the outline of the camera's view volume. The caster's sphere
 * (grown by the shadow filter's reach) is tested against that outline: no
 * depth along the light is used, so it holds whichever way the light points.
 * The view volume has to be this frame's, before the main pass sets its
 * matrices: it is predicted from the camera object the shadow pass is given
 * (the place of the view-projection in it is found by search and then checked
 * every frame against the matrix the main pass really uses; the test only
 * runs after 60 frames of agreement and stops at the first difference).
 * Value 1 leaves frames with a plane reflection alone (a reflection can show
 * ground outside the view); 2 culls there too.
 *
 * @license BSD 3-Clause License
 *          See LICENSE file in the project root for full license text.
 */
#include "engine/visibility.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>

#include <atomic>
#include <mutex>
#include <iterator>
#include "core/logging.h"
#include "core/live_ptr.h"
#include "core/memory_helpers.h"
#include "engine/state_layout.h"
#include "gpu/occlusion_proxy.h"

REXCVAR_DECLARE(bool, bd_occlusion_skip);
REXCVAR_DECLARE(bool, bd_frame_profile);
REXCVAR_DEFINE_INT32(bd_shadow_cull_unseen, 0, "Switch",
                     "Sun shadow casters whose shadow cannot fall inside the "
                     "camera's view are not drawn into the shadow map. 0 off, "
                     "1 on except in frames with a plane reflection, 2 on "
                     "there too (a reflection could then miss the shadow of "
                     "something outside the view). Read at start.");

REXCVAR_DEFINE_DOUBLE(bd_anim_far_half_rate, 0.0, "Switch",
                      "Characters that look smaller than this share of the "
                      "screen's height (0.15: under 15 %) are posed every other "
                      "frame: their animation keeps its speed, its pose "
                      "changes 15 times a second instead of 30. 0 off. Read at "
                      "start.");

namespace bd::engine::vis {
namespace {

using rex::be_f32;
using rex::be_u32;

constexpr u32 kViewEye = 288;    // the view object's eye, its target at +300
constexpr u32 kViewTarget = 300;
constexpr u32 kViewSearchBytes = 0x300;

struct Config {
  bool occlusion = false;
  int shadow = 0;
  float animFar = 0.0f; // bd_anim_far_half_rate
  bool any = false;
};
const Config &Cfg() {
  static const Config c = [] {
    Config v;
    v.occlusion = REXCVAR_GET(bd_occlusion_skip);
    v.shadow = REXCVAR_GET(bd_shadow_cull_unseen);
    const double far = REXCVAR_GET(bd_anim_far_half_rate);
    v.animFar = far > 0.0 && far < 1.0 ? float(far) : 0.0f;
    v.any = v.occlusion || v.shadow > 0 || v.animFar > 0.0f;
    // Always, so a run's log says whether the toml's lines were read.
    BD_INFO("[visibility] bd_occlusion_skip = {}, bd_shadow_cull_unseen = {}, "
            "bd_anim_far_half_rate = {}, bd_frame_profile = {}",
            v.occlusion, v.shadow, v.animFar, REXCVAR_GET(bd_frame_profile));
    return v;
  }();
  return c;
}

void Read(const be_f32 *p, float *out, int n) {
  for (int i = 0; i < n; ++i)
    out[i] = float(p[i]);
}

bool SameWords(u32 a, u32 b, int n) {
  auto *pa = bd::mem::live_at<be_u32>(a);
  auto *pb = bd::mem::live_at<be_u32>(b);
  if (!pa || !pb)
    return false;
  for (int i = 0; i < n; ++i)
    if (u32(pa[i]) != u32(pb[i]))
      return false;
  return true;
}
bool InSunPass() {
  return SameWords(bd::engine::addr::kRenderView,
                   bd::engine::addr::kShadowLightView, 16);
}
bool InShadowPass() {
  return InSunPass() || SameWords(bd::engine::addr::kRenderView,
                                  bd::engine::addr::kCubeShadowLightView, 16);
}

// A node's bounding sphere in the world, as bdSceneNodeCullTraverse moves it.
bool NodeSphere(const PPCContext &ctx, float center[3], float &radius) {
  const auto *m = bd::mem::live_at<be_f32>(ctx.r5.u32);
  const auto *c = bd::mem::live_at<be_f32>(ctx.r3.u32 + 20);
  const auto *r = bd::mem::live_at<be_f32>(ctx.r3.u32 + 32);
  const auto *scale = bd::mem::live_at<be_f32>(ctx.r6.u32 + 44);
  if (!m || !c || !r || !scale)
    return false;
  const float cx = c[0], cy = c[1], cz = c[2];
  for (int i = 0; i < 3; ++i)
    center[i] = cx * float(m[i]) + cy * float(m[4 + i]) + cz * float(m[8 + i]) +
                float(m[12 + i]);
  radius = float(*r) * float(*scale);
  return std::isfinite(center[0] + center[1] + center[2] + radius) &&
         radius > 0.0f;
}

// ---- the Draw Thread's state (one thread: no locks) ----

// The latest g_mViewProj written outside a shadow pass. A view can set
// several (the sky first, without the camera's translation, then the scene):
// an object is tested with the one in force at its own draws.
struct ViewProj {
  float c[16] = {}; // registers 32..35: clip = (dot(p, c0), .. dot(p, c3))
  u32 view = 0;
  u32 frame = ~0u;
  u32 serial = 0;   // counts the writes
};

struct Test { // one submitted rectangle
  u32 token = ~0u;
  float eye[3] = {}, dir[3] = {};
  float center[3] = {};
  float inside = 0.0f;   // nodes within this of 'center' are covered
  float eyeSlack = 0.0f; // and the eye may have moved this far
};
struct Object {
  Test tests[4];
  u32 next = 0;
  u32 lastToken = ~0u; // the newest answer counted in 'zeros'
  u32 zeros = 0;       // answers in a row with no fragment
  u32 lastSeen = 0;
};

struct Scope {
  bool active = false, testable = false;
  bool measure = false; // bd_anim_far_half_rate: the object's size on screen
  u32 objectAddr = 0;
  u32 vpSerial = 0;   // g.vp.serial at the object's last node
  bool vpMixed = false; // its nodes were drawn under different matrices
  bool vpSeen = false;
  ViewProj vp;
  u64 key = 0;
  Object *object = nullptr;
  const Test *hidden = nullptr; // nodes inside it are left out
  float eye[3] = {}, dir[3] = {};
  struct Node {
    float c[3], r;
  };
  std::vector<Node> nodes;
};

struct OcclusionStats {
  u64 objects = 0, tested = 0, hiddenObjects = 0, nodes = 0, skipped = 0;
  u64 noViewProj = 0, nearEye = 0;
};

struct ShadowCull {
  // The view-projection inside the view object: found by search.
  int mode = 0; // 0 unknown, 1 one matrix, 2 view then projection
  u32 offA = 0, offB = 0;
  bool transposed = false, swapped = false;
  u32 searches = 0, nextSearchFrame = 0;
  u32 agree = 0; // frames in a row the prediction matched
  bool logged = false;
  // This frame.
  u32 camera = 0;
  u32 frame = ~0u;
  bool predicted = false, verified = false;
  float prediction[16] = {};
  bool hullTried = false, hullReady = false;
  bool lightRejected = false;
  bool everOn = false;     // this place gave 60 agreeing frames once
  u32 failsSinceFound = 0;
  bool sawWrite = false;   // the camera's view set a matrix, none agreed yet
  float firstWrite[16] = {};
  // The scene camera's place and direction in the last frame that had a hull
  // built, and what it moved since (see BuildHull).
  float lastEye[3] = {}, lastDir[3] = {};
  u32 lastPoseFrame = ~0u - 8;
  float hullMargin = 0.0f;
  float lightScale = 1.0f; // world length to light-plane length, at most
  float light[16] = {};
  float hull[16][2] = {};
  int hullCount = 0;
  u32 reflectionFrame = ~0u - 8;
  u64 seen = 0, culled = 0, failures = 0;
};

struct State {
  u32 frame = 0;
  u32 view = 0;
  ViewProj vp;
  Scope scope;
  std::unordered_map<u64, Object> objects;
  OcclusionStats stats;
  ShadowCull shadow;
  std::chrono::steady_clock::time_point lastLog{};
};
State g;

// bd_anim_far_half_rate: each object's largest size on screen in the frame
// (a share of the screen's height), written by the Draw Thread at the end of
// the object, read by the Main Thread when it animates.
struct AnimSize {
  float share = 0.0f;
  u32 frame = 0;
};
std::mutex g_animMutex;
std::unordered_map<u32, AnimSize> g_animSizes;
std::atomic<u32> g_animFrame{0};
constexpr u32 kAnimSizeAge = 4; // frames a size stays usable

constexpr float kTurnCos = 0.99863f;  // 3 degrees
constexpr float kTurnTan = 0.05241f;
constexpr float kNodeSlack = 0.5f;    // of the object's radius
constexpr float kEyeSlack = 1.0f;
// Frames an answer stays usable: it comes back when the GPU has finished its
// frame, a few frames after the test (the render queue and the frame ring);
// the camera check below is what keeps it safe.
constexpr u32 kMaxAge = 8;
constexpr u32 kZerosNeeded = 2;

bool ViewPose(u32 view, float eye[3], float dir[3]) {
  const auto *e = bd::mem::live_at<be_f32>(view + kViewEye);
  const auto *t = bd::mem::live_at<be_f32>(view + kViewTarget);
  if (!e || !t)
    return false;
  float len = 0.0f;
  for (int i = 0; i < 3; ++i) {
    eye[i] = float(e[i]);
    dir[i] = float(t[i]) - eye[i];
    len += dir[i] * dir[i];
  }
  len = std::sqrt(len);
  if (!(len > 1e-6f) || !std::isfinite(len))
    return false;
  for (int i = 0; i < 3; ++i)
    dir[i] /= len;
  return true;
}

float Dist(const float a[3], const float b[3]) {
  const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
  return std::sqrt(x * x + y * y + z * z);
}

// The newest answer for the object, and whether it lets its nodes be left out.
const Test *Decide(Scope &sc) {
  Object &o = *sc.object;
  bd::gpu::occlusion_proxy::Result r;
  if (!bd::gpu::occlusion_proxy::Latest(sc.key, r))
    return nullptr;
  if (r.token != o.lastToken) {
    // Tokens are frames: a gap means a frame went untested.
    const bool next = o.lastToken != ~0u && r.token - o.lastToken <= 2;
    o.zeros = r.samples == 0 ? (next ? o.zeros + 1 : 1) : 0;
    o.lastToken = r.token;
  }
  if (r.samples != 0 || o.zeros < kZerosNeeded || g.frame - r.token > kMaxAge)
    return nullptr;
  for (const Test &t : o.tests) {
    if (t.token != r.token)
      continue;
    float dot = 0.0f;
    for (int i = 0; i < 3; ++i)
      dot += t.dir[i] * sc.dir[i];
    if (dot < kTurnCos || Dist(t.eye, sc.eye) > t.eyeSlack)
      return nullptr;
    return &t;
  }
  return nullptr;
}

// The nodes' bounding sphere: the middle of their box, the farthest reach.
void NodesSphere(const Scope &sc, float center[3], float &radius) {
  float lo[3], hi[3];
  for (int i = 0; i < 3; ++i) {
    lo[i] = 1e30f;
    hi[i] = -1e30f;
  }
  for (const auto &n : sc.nodes)
    for (int i = 0; i < 3; ++i) {
      lo[i] = std::min(lo[i], n.c[i] - n.r);
      hi[i] = std::max(hi[i], n.c[i] + n.r);
    }
  for (int i = 0; i < 3; ++i)
    center[i] = 0.5f * (lo[i] + hi[i]);
  radius = 0.0f;
  for (const auto &n : sc.nodes)
    radius = std::max(radius, Dist(n.c, center) + n.r);
}

// bd_anim_far_half_rate: the object's height on screen as a share of the
// screen's (its sphere's diameter over the 2 units of clip space), kept as
// the largest of the frame's views. An object too near the eye to measure
// counts as large.
void MeasureSize(const Scope &sc) {
  if (sc.nodes.empty() || !sc.vpSeen || sc.vpMixed || sc.vp.view != g.view ||
      sc.vp.frame != g.frame)
    return;
  float center[3], radius;
  NodesSphere(sc, center, radius);
  const float *c = sc.vp.c;
  const float w = center[0] * c[12] + center[1] * c[13] + center[2] * c[14] +
                  c[15];
  const float ly = std::sqrt(c[4] * c[4] + c[5] * c[5] + c[6] * c[6]);
  const float lw = std::sqrt(c[12] * c[12] + c[13] * c[13] + c[14] * c[14]);
  float share = 1.0f;
  if (w - radius * lw > 1e-3f && std::isfinite(w))
    share = std::min(1.0f, radius * ly / (w - radius * lw));
  std::lock_guard lock(g_animMutex);
  AnimSize &a = g_animSizes[sc.objectAddr];
  if (a.frame != g.frame) {
    a.frame = g.frame;
    a.share = share;
  } else {
    a.share = std::max(a.share, share);
  }
}

void SubmitTest(Scope &sc) {
  OcclusionStats &st = g.stats;
  if (sc.nodes.empty())
    return;
  if (!sc.vpSeen || sc.vpMixed || sc.vp.view != g.view ||
      sc.vp.frame != g.frame) {
    ++st.noViewProj;
    return;
  }
  float center[3], radius;
  NodesSphere(sc, center, radius);

  const float inside = radius * (1.0f + kNodeSlack);
  const float eyeSlack = radius * kEyeSlack;
  const float tested = inside + eyeSlack;
  const float *c = sc.vp.c;
  const auto row = [&](int i) {
    return center[0] * c[4 * i] + center[1] * c[4 * i + 1] +
           center[2] * c[4 * i + 2] + c[4 * i + 3];
  };
  const auto len = [&](int i) {
    return std::sqrt(c[4 * i] * c[4 * i] + c[4 * i + 1] * c[4 * i + 1] +
                     c[4 * i + 2] * c[4 * i + 2]);
  };
  const float nw = len(3);
  const float w = row(3);
  const float wNear = w - tested * nw, wFar = w + tested * nw;
  // The eye inside or next to the bounds: no test, the object is drawn.
  if (!(nw > 1e-6f) || !(wNear > 0.05f * tested * nw) || !std::isfinite(wFar)) {
    ++st.nearEye;
    return;
  }
  float ndc[4]; // x0 y0 x1 y1
  for (int axis = 0; axis < 2; ++axis) {
    const float v = row(axis), reach = tested * len(axis);
    const float lo_n = v - reach, hi_n = v + reach;
    // The turn margin, larger toward the screen's edge (2.5: sec^2 of ~50 deg).
    const float turn = 2.5f * kTurnTan * len(axis) / nw;
    ndc[axis] = (lo_n < 0.0f ? lo_n / wNear : lo_n / wFar) - turn;
    ndc[2 + axis] = (hi_n > 0.0f ? hi_n / wNear : hi_n / wFar) + turn;
  }
  // Depth along the view: z_clip = a * w + b, so z_ndc = a + b / w.
  const float a =
      (c[8] * c[12] + c[9] * c[13] + c[10] * c[14]) / (nw * nw);
  const float b = c[11] - a * c[15];
  if (!(std::fabs(b) > 1e-9f) || !std::isfinite(a + b))
    return;
  const float z = a + b / wNear;

  Test &t = sc.object->tests[sc.object->next++ & 3];
  t.token = g.frame;
  std::copy(sc.eye, sc.eye + 3, t.eye);
  std::copy(sc.dir, sc.dir + 3, t.dir);
  std::copy(center, center + 3, t.center);
  t.inside = inside;
  t.eyeSlack = eyeSlack;
  ++st.tested;
  bd::gpu::occlusion_proxy::Submit(sc.key, g.frame, ndc[0], ndc[1], ndc[2],
                                   ndc[3], z, b < 0.0f);
}

// ---- shadow casters ----

bool Invert4(const double m[16], double inv[16]) {
  double a[4][8];
  for (int r = 0; r < 4; ++r)
    for (int col = 0; col < 8; ++col)
      a[r][col] = col < 4 ? m[4 * r + col] : (col - 4 == r ? 1.0 : 0.0);
  for (int col = 0; col < 4; ++col) {
    int best = col;
    for (int r = col + 1; r < 4; ++r)
      if (std::fabs(a[r][col]) > std::fabs(a[best][col]))
        best = r;
    if (!(std::fabs(a[best][col]) > 1e-20))
      return false;
    std::swap_ranges(a[col], a[col] + 8, a[best]);
    const double d = a[col][col];
    for (int k = 0; k < 8; ++k)
      a[col][k] /= d;
    for (int r = 0; r < 4; ++r) {
      if (r == col)
        continue;
      const double f = a[r][col];
      for (int k = 0; k < 8; ++k)
        a[r][k] -= f * a[col][k];
    }
  }
  for (int r = 0; r < 4; ++r)
    for (int col = 0; col < 4; ++col)
      inv[4 * r + col] = a[r][4 + col];
  return true;
}

bool Close(const float *a, const float *b, float tolerance) {
  float scale = 0.0f, diff = 0.0f;
  for (int i = 0; i < 16; ++i) {
    scale = std::max(scale, std::fabs(b[i]));
    diff = std::max(diff, std::fabs(a[i] - b[i]));
  }
  return std::isfinite(diff) && scale > 0.0f && diff <= tolerance * scale;
}

void Transpose(const float *m, float *out) {
  for (int r = 0; r < 4; ++r)
    for (int col = 0; col < 4; ++col)
      out[4 * col + r] = m[4 * r + col];
}
void Mul(const float *x, const float *y, float *out) {
  for (int r = 0; r < 4; ++r)
    for (int col = 0; col < 4; ++col) {
      float s = 0.0f;
      for (int k = 0; k < 4; ++k)
        s += x[4 * r + k] * y[4 * k + col];
      out[4 * r + col] = s;
    }
}

// Registers 32..35 as the view object would give them, by the found layout.
bool Predict(const ShadowCull &sh, u32 view, float out[16]) {
  const auto *words = bd::mem::try_at<be_f32>(view);
  if (!words || !sh.mode)
    return false;
  float x[16], y[16], m[16];
  Read(words + sh.offA / 4, x, 16);
  if (sh.mode == 1) {
    std::copy(x, x + 16, m);
  } else {
    Read(words + sh.offB / 4, y, 16);
    if (sh.swapped)
      Mul(y, x, m);
    else
      Mul(x, y, m);
  }
  if (sh.transposed)
    Transpose(m, out);
  else
    std::copy(m, m + 16, out);
  return true;
}

// Where in the view object the matrix behind registers 32..35 is.
void Search(ShadowCull &sh, u32 view, const float actual[16]) {
  const auto *words = bd::mem::try_at<be_f32>(view);
  if (!words)
    return;
  const int count = int(kViewSearchBytes / 4);
  std::vector<float> f(count);
  Read(words, f.data(), count);
  float actualT[16];
  Transpose(actual, actualT);
  for (int a = 0; a + 16 <= count; ++a) {
    for (int t = 0; t < 2; ++t)
      if (Close(&f[a], t ? actualT : actual, 1e-6f)) {
        sh.mode = 1;
        sh.offA = u32(a) * 4;
        sh.transposed = t != 0;
        return;
      }
  }
  // Two matrices whose product it is: only blocks that look like a matrix
  // (finite, not all zero, a 0 or 1 somewhere in the last column or row).
  std::vector<int> blocks;
  for (int a = 0; a + 16 <= count; ++a) {
    bool ok = true, any = false;
    for (int i = 0; i < 16 && ok; ++i) {
      ok = std::isfinite(f[a + i]) && std::fabs(f[a + i]) < 1e7f;
      any = any || f[a + i] != 0.0f;
    }
    if (ok && any && (f[a + 15] == 1.0f || f[a + 15] == 0.0f))
      blocks.push_back(a);
  }
  float m[16];
  for (int a : blocks)
    for (int b : blocks) {
      if (a == b)
        continue;
      Mul(&f[a], &f[b], m);
      for (int t = 0; t < 2; ++t)
        if (Close(m, t ? actualT : actual, 1e-4f)) {
          sh.mode = 2;
          sh.offA = u32(a) * 4;
          sh.offB = u32(b) * 4;
          sh.swapped = false;
          sh.transposed = t != 0;
          return;
        }
    }
}

void ViewEndMismatch(const float actual[16]);

// A camera's view-projection takes the camera's own eye to x = y = w = 0. The
// sky's (drawn first, without the camera's translation) does not, unless the
// eye is at the origin: only a matrix that does is the scene's.
bool EyeCentered(u32 view, const float c[16]) {
  float eye[3], dir[3];
  if (!ViewPose(view, eye, dir))
    return false;
  const float e = std::sqrt(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
  for (int row : {0, 1, 3}) {
    const float *r = c + 4 * row;
    const float n = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    const float v = eye[0] * r[0] + eye[1] * r[1] + eye[2] * r[2] + r[3];
    if (!(std::fabs(v) <= 1e-3f * (n * e + std::fabs(r[3])) + 1e-3f * n))
      return false;
  }
  return true;
}

// The main pass has set a matrix: is it what the shadow pass predicted?
void VerifyPrediction(const float actual[16]) {
  ShadowCull &sh = g.shadow;
  if (sh.frame != g.frame || sh.verified || g.view != sh.camera || !sh.camera)
    return;
  // The camera's view sets several matrices (the sky's first): any of them
  // agreeing is the agreement; none by the view's end is a difference.
  if (sh.mode && sh.predicted && Close(sh.prediction, actual, 2e-4f) &&
      EyeCentered(sh.camera, actual)) {
    sh.verified = true;
    sh.sawWrite = false;
    if (++sh.agree == 60 && !sh.logged) {
      sh.logged = true;
      sh.everOn = true;
      BD_INFO("[shadow-cull] 60 frames of agreement: on");
    }
    return;
  }
  if (sh.mode) {
    if (!sh.sawWrite)
      std::memcpy(sh.firstWrite, actual, sizeof(sh.firstWrite));
    sh.sawWrite = true;
    return;
  }
  // Only the scene's matrix is searched for: one centered on the camera's
  // eye (5806a78-631dc50 learned a menu's identity matrix at +0x8c).
  if (!EyeCentered(sh.camera, actual))
    return;
  sh.verified = true;
  if (!sh.mode) {
    if (g.frame >= sh.nextSearchFrame && sh.searches < 20) {
      ++sh.searches;
      sh.nextSearchFrame = g.frame + 120;
      Search(sh, sh.camera, actual);
      sh.everOn = false;
      sh.failsSinceFound = 0;
      if (sh.mode)
        BD_INFO("[shadow-cull] the view's matrix is in the view object at "
                "+{:#x}{} ({}{}): checking it for 60 frames",
                sh.offA, sh.mode == 2 ? fmt::format(" and +{:#x}", sh.offB) : "",
                sh.mode == 2 ? "view times projection" : "one matrix",
                sh.transposed ? ", transposed" : "");
      else if (sh.searches == 20)
        BD_INFO("[shadow-cull] the view's matrix was not found in the view "
                "object: bd_shadow_cull_unseen does nothing");
    }
    return;
  }
  ViewEndMismatch(actual);
}

// The camera's view ended (or the frame did) and no matrix it set agreed.
void ViewEndMismatch(const float actual[16]) {
  ShadowCull &sh = g.shadow;
  {
    if (sh.agree >= 60 || sh.failures < 4 || sh.failures % 200 == 0) {
      // How far off, and whether the camera object read now (at the main
      // pass) gives the matrix: then the game changed it after the shadow
      // pass read it.
      float now[16];
      const bool readNow = Predict(sh, sh.camera, now);
      float diff = 0.0f, scale = 0.0f;
      for (int i = 0; i < 16; ++i) {
        scale = std::max(scale, std::fabs(actual[i]));
        diff = std::max(diff, std::fabs(sh.prediction[i] - actual[i]));
      }
      BD_INFO("[shadow-cull] the predicted view matrix differed from the main "
              "pass's after {} frames of agreement (by {:.2e} of {:.2e}{}; "
              "read again now it {}): off until 60 agree again",
              sh.agree, diff, scale, sh.predicted ? "" : ", no prediction",
              !readNow ? "cannot be read"
              : Close(now, actual, 2e-4f) ? "matches" : "differs too");
    }
    ++sh.failures;
    // A place that has not given 60 agreeing frames in 300 differences is
    // not the scene's matrix: search again.
    if (++sh.failsSinceFound >= 300 && !sh.everOn) {
      BD_INFO("[shadow-cull] +{:#x} never agreed for 60 frames: searching "
              "again",
              sh.offA);
      sh.mode = 0;
      sh.failsSinceFound = 0;
      sh.nextSearchFrame = g.frame;
    }
    sh.agree = 0;
    sh.logged = false;
  }
}

void CloseCameraView() {
  ShadowCull &sh = g.shadow;
  if (sh.sawWrite && !sh.verified && sh.frame == g.frame) {
    sh.verified = true;
    sh.sawWrite = false;
    ViewEndMismatch(sh.firstWrite);
  }
}

float Cross(const float o[2], const float a[2], const float b[2]) {
  return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]);
}

// The outline of the predicted view volume on the plane across the light.
void BuildHull(ShadowCull &sh) {
  sh.hullTried = true;
  sh.hullReady = false;
  if (!sh.predicted || sh.agree < 60 || !InSunPass())
    return;
  const auto *lv = bd::mem::try_at<be_f32>(bd::engine::addr::kRenderView);
  if (!lv)
    return;
  Read(lv, sh.light, 16);
  // The light's matrix has to be affine with row vectors (translation in
  // 12..14, as the engine's world matrices): a sun's view or orthographic
  // view-projection. Transposed, it is turned; anything else (a perspective
  // light) and nothing is culled.
  const auto small = [](float v, float scale) {
    return std::fabs(v) <= 1e-4f * scale;
  };
  float scale = 0.0f;
  for (float v : sh.light)
    scale = std::max(scale, std::fabs(v));
  const float *L = sh.light;
  if (!(scale > 0.0f) || !std::isfinite(scale))
    return;
  if (!(small(L[3], scale) && small(L[7], scale) && small(L[11], scale) &&
        std::fabs(L[15] - 1.0f) <= 1e-4f)) {
    if (small(L[12], scale) && small(L[13], scale) && small(L[14], scale) &&
        std::fabs(L[15] - 1.0f) <= 1e-4f) {
      float t[16];
      Transpose(L, t);
      std::copy(t, t + 16, sh.light);
    } else {
      if (!sh.lightRejected)
        BD_INFO("[shadow-cull] the sun's matrix is not affine ({} {} {} {}): "
                "no caster is culled",
                L[3], L[7], L[11], L[15]);
      sh.lightRejected = true;
      return;
    }
  }
  // Row vectors: clip = p * M with M[r][c] = register c's component r.
  double m[16], inv[16];
  for (int r = 0; r < 4; ++r)
    for (int col = 0; col < 4; ++col)
      m[4 * r + col] = sh.prediction[4 * col + r];
  if (!Invert4(m, inv))
    return;
  // The main pass can use a slightly different matrix than the one predicted
  // here (the game moves the camera between the two passes: 9215cd7's run,
  // differences of up to 0.4 % of the matrix in 237 frames, found only after
  // the shadow map was drawn). That is part of one frame's camera movement, so
  // the room for it follows the movement since the last frame: twice the
  // distance the eye went, and a view volume a tenth wider and taller for the
  // turn (more than 2 degrees at the top and bottom, more at the sides). A cut
  // or a faster turn, and this frame culls nothing. (Until 2026-12-30 the room
  // was 5 % of the outline's size: with the far plane past the town, more than
  // the town, so nothing was culled.)
  float eye[3], dir[3];
  if (!(std::fabs(inv[11]) > 1e-12))
    return;
  for (int i = 0; i < 3; ++i) // the point with clip x = y = w = 0
    eye[i] = float(inv[8 + i] / inv[11]);
  const double dirLength =
      std::sqrt(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]);
  if (!(dirLength > 1e-12))
    return;
  for (int i = 0; i < 3; ++i) // w grows along the view direction
    dir[i] = float(m[4 * i + 3] / dirLength);
  // The shadow map may be drawn every 2nd to 4th frame only.
  const bool follows = g.frame - sh.lastPoseFrame - 1u < 4u;
  float moved2 = 0.0f, turn = 0.0f;
  for (int i = 0; i < 3; ++i) {
    const float d = eye[i] - sh.lastEye[i];
    moved2 += d * d;
    turn += dir[i] * sh.lastDir[i];
  }
  std::copy(eye, eye + 3, sh.lastEye);
  std::copy(dir, dir + 3, sh.lastDir);
  sh.lastPoseFrame = g.frame;
  constexpr float kCosTurn = 0.99966f; // 1.5 degrees
  if (!follows || !(turn > kCosTurn) || !std::isfinite(moved2))
    return;
  constexpr double kWider = 1.1;
  float pts[8][2];
  for (int i = 0; i < 8; ++i) {
    const double clip[4] = {i & 1 ? kWider : -kWider, i & 2 ? kWider : -kWider,
                            i & 4 ? 1.0 : 0.0, 1.0};
    double p[4];
    for (int col = 0; col < 4; ++col)
      p[col] = clip[0] * inv[col] + clip[1] * inv[4 + col] +
               clip[2] * inv[8 + col] + clip[3] * inv[12 + col];
    if (!(std::fabs(p[3]) > 1e-12) || !std::isfinite(p[0] + p[1] + p[2] + p[3]))
      return;
    const double x = p[0] / p[3], y = p[1] / p[3], z = p[2] / p[3];
    for (int j = 0; j < 2; ++j)
      pts[i][j] = float(x * sh.light[j] + y * sh.light[4 + j] +
                        z * sh.light[8 + j] + sh.light[12 + j]);
    if (!std::isfinite(pts[i][0] + pts[i][1]))
      return;
  }
  // A world distance d is at most d * sqrt(|col0|^2 + |col1|^2) on the plane
  // (a bound on the 2x3 part's norm, whatever its scaling or skew).
  {
    float n2 = 0.0f;
    for (int j = 0; j < 2; ++j)
      for (int r = 0; r < 3; ++r)
        n2 += sh.light[4 * r + j] * sh.light[4 * r + j];
    sh.lightScale = std::sqrt(n2);
    if (!(sh.lightScale > 0.0f) || !std::isfinite(sh.lightScale))
      return;
  }
  // Monotone chain, counter-clockwise.
  {
    int order[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    std::sort(order, order + 8, [&](int i, int j) {
      return pts[i][0] < pts[j][0] ||
             (pts[i][0] == pts[j][0] && pts[i][1] < pts[j][1]);
    });
    float sorted[8][2];
    for (int i = 0; i < 8; ++i) {
      sorted[i][0] = pts[order[i]][0];
      sorted[i][1] = pts[order[i]][1];
    }
    std::memcpy(pts, sorted, sizeof(pts));
  }
  int k = 0;
  for (int i = 0; i < 8; ++i) {
    while (k >= 2 && Cross(sh.hull[k - 2], sh.hull[k - 1], pts[i]) <= 0.0f)
      --k;
    sh.hull[k][0] = pts[i][0];
    sh.hull[k++][1] = pts[i][1];
  }
  for (int i = 6, lower = k + 1; i >= 0; --i) {
    while (k >= lower && Cross(sh.hull[k - 2], sh.hull[k - 1], pts[i]) <= 0.0f)
      --k;
    sh.hull[k][0] = pts[i][0];
    sh.hull[k++][1] = pts[i][1];
  }
  sh.hullCount = k - 1;
  sh.hullReady = sh.hullCount >= 3;
  sh.hullMargin = 2.0f * std::sqrt(moved2) * sh.lightScale;
  if (!std::isfinite(sh.hullMargin))
    sh.hullReady = false;
}

// Distance from p to the hull, 0 inside.
float HullDistance(const ShadowCull &sh, const float p[2]) {
  bool inside = true;
  float best = 1e30f;
  for (int i = 0; i < sh.hullCount; ++i) {
    const float *a = sh.hull[i], *b = sh.hull[(i + 1) % sh.hullCount];
    if (Cross(a, b, p) < 0.0f)
      inside = false;
    const float ex = b[0] - a[0], ey = b[1] - a[1];
    const float l2 = ex * ex + ey * ey;
    float t = l2 > 0.0f ? ((p[0] - a[0]) * ex + (p[1] - a[1]) * ey) / l2 : 0.0f;
    t = std::clamp(t, 0.0f, 1.0f);
    const float dx = p[0] - (a[0] + t * ex), dy = p[1] - (a[1] + t * ey);
    best = std::min(best, dx * dx + dy * dy);
  }
  return inside ? 0.0f : std::sqrt(best);
}

void LogStats() {
  const auto now = std::chrono::steady_clock::now();
  if (now - g.lastLog < std::chrono::seconds(10))
    return;
  const bool first = g.lastLog == std::chrono::steady_clock::time_point{};
  g.lastLog = now;
  if (first)
    return;
  if (Cfg().occlusion) {
    OcclusionStats &t = g.stats;
    BD_INFO("[occlusion-skip] 10 s: {} objects in testable views, {} tested "
            "({} had no view matrix yet, {} with the eye in their bounds), {} "
            "left out; nodes: {} of {} left out",
            t.objects, t.tested, t.noViewProj, t.nearEye, t.hiddenObjects,
            t.skipped, t.nodes);
    t = OcclusionStats{};
  }
  if (Cfg().shadow > 0) {
    ShadowCull &sh = g.shadow;
    BD_INFO("[shadow-cull] 10 s: {} of {} sun shadow casters left out ({}; "
            "{} frames of agreement, {} differences so far)",
            sh.culled, sh.seen,
            sh.agree >= 60 ? "on" : sh.mode ? "checking" : "searching",
            sh.agree, sh.failures);
    sh.culled = sh.seen = 0;
  }
  // Objects not drawn for a long time.
  for (auto it = g.objects.begin(); it != g.objects.end();)
    it = g.frame - it->second.lastSeen > 600 ? g.objects.erase(it)
                                             : std::next(it);
}

} // namespace

bool Active() { return Cfg().any; }

void NoteViewProj(u32 rows) {
  if (!Cfg().any || !g.view)
    return;
  const auto *p = bd::mem::live_at<be_f32>(rows);
  if (!p)
    return;
  // A shadow pass sets the light's matrix through the same registers.
  if (InShadowPass())
    return;
  float c[16];
  Read(p, c, 16);
  if (g.vp.view == g.view && g.vp.frame == g.frame &&
      std::memcmp(c, g.vp.c, sizeof(c)) == 0)
    return;
  std::memcpy(g.vp.c, c, sizeof(c));
  g.vp.view = g.view;
  g.vp.frame = g.frame;
  ++g.vp.serial;
  if (Cfg().shadow > 0)
    VerifyPrediction(g.vp.c);
}

void SetRenderView(u32 view_object) {
  if (!Cfg().any)
    return;
  if (view_object != g.view && Cfg().shadow > 0 && g.view == g.shadow.camera)
    CloseCameraView();
  g.view = view_object;
}

void RenderFrameEnd() {
  bd::mem::LivePagesNextFrame();
  if (!Cfg().any)
    return;
  if (Cfg().shadow > 0)
    CloseCameraView();
  ++g.frame;
  if (Cfg().animFar > 0.0f) {
    g_animFrame.store(g.frame, std::memory_order_relaxed);
    // Objects not drawn for a while (gone, or out of every view).
    if ((g.frame & 255) == 0) {
      std::lock_guard lock(g_animMutex);
      for (auto it = g_animSizes.begin(); it != g_animSizes.end();)
        it = g.frame - it->second.frame > 64 ? g_animSizes.erase(it)
                                               : std::next(it);
    }
  }
  LogStats();
}

void ObjectBegin(u32 object) {
  if (!Cfg().occlusion && !(Cfg().animFar > 0.0f))
    return;
  Scope &sc = g.scope;
  sc.active = true;
  sc.testable = false;
  sc.hidden = nullptr;
  sc.nodes.clear();
  sc.vpSeen = sc.vpMixed = false;
  sc.objectAddr = object;
  sc.measure = Cfg().animFar > 0.0f && object && g.view && !InShadowPass();
  if (!Cfg().occlusion || !object || !g.view ||
      !bd::gpu::occlusion_proxy::Enabled() || InShadowPass() ||
      !ViewPose(g.view, sc.eye, sc.dir))
    return;
  sc.testable = true;
  sc.key = (u64(g.view) << 32) | object;
  sc.object = &g.objects[sc.key];
  sc.object->lastSeen = g.frame;
  sc.hidden = Decide(sc);
  ++g.stats.objects;
  g.stats.hiddenObjects += sc.hidden != nullptr;
}

void ObjectEnd() {
  Scope &sc = g.scope;
  if (!sc.active)
    return;
  sc.active = false;
  if (sc.testable && !sc.nodes.empty()) {
    SubmitTest(sc);
  }
  if (sc.measure)
    MeasureSize(sc);
}

bool NodeHidden(const PPCContext &ctx) {
  Scope &sc = g.scope;
  if (!sc.active || (!sc.testable && !sc.measure))
    return false;
  Scope::Node n;
  if (!NodeSphere(ctx, n.c, n.r))
    return false;
  ++g.stats.nodes;
  // The matrix these draws use: the latest written (the game sets it before
  // the draws it is for).
  if (!sc.vpSeen) {
    sc.vp = g.vp;
    sc.vpSeen = true;
  } else if (g.vp.serial != sc.vp.serial) {
    sc.vpMixed = true;
  }
  if (sc.nodes.size() < 256)
    sc.nodes.push_back(n);
  if (!sc.testable)
    return false;
  if (!sc.hidden || Dist(n.c, sc.hidden->center) + n.r > sc.hidden->inside)
    return false;
  ++g.stats.skipped;
  return true;
}

void ShadowPassOpen(u32 camera) {
  if (Cfg().shadow <= 0)
    return;
  ShadowCull &sh = g.shadow;
  sh.camera = camera;
  sh.frame = g.frame;
  sh.verified = false;
  sh.sawWrite = false;
  sh.hullTried = false;
  sh.hullReady = false;
  sh.predicted = camera && Predict(sh, camera, sh.prediction);
}

bool ShadowCasterUnseen(const PPCContext &ctx, double world_radius,
                        double texel) {
  if (Cfg().shadow <= 0)
    return false;
  ShadowCull &sh = g.shadow;
  if (sh.frame != g.frame)
    return false;
  if (!sh.hullTried)
    BuildHull(sh);
  if (!sh.hullReady)
    return false;
  if (Cfg().shadow == 1 && g.frame - sh.reflectionFrame <= 2)
    return false;
  float center[3], radius;
  if (!NodeSphere(ctx, center, radius))
    return false;
  ++sh.seen;
  float p[2];
  for (int j = 0; j < 2; ++j)
    p[j] = center[0] * sh.light[j] + center[1] * sh.light[4 + j] +
           center[2] * sh.light[8 + j] + sh.light[12 + j];
  // The shadow filter reads a few texels around a point; 5 % for rounding.
  const float reach =
      float((world_radius * 1.05 + 6.0 * texel) * double(sh.lightScale)) +
      sh.hullMargin;
  if (!(HullDistance(sh, p) > reach))
    return false;
  ++sh.culled;
  return true;
}

bool AnimLodOn() { return Cfg().animFar > 0.0f; }

bool AnimFar(u32 object) {
  if (!(Cfg().animFar > 0.0f) || !object)
    return false;
  const u32 frame = g_animFrame.load(std::memory_order_relaxed);
  std::lock_guard lock(g_animMutex);
  const auto it = g_animSizes.find(object);
  if (it == g_animSizes.end() || frame - it->second.frame > kAnimSizeAge)
    return false;
  return it->second.share < Cfg().animFar;
}

void NoteReflectionDraw() {
  if (Cfg().shadow > 0)
    g.shadow.reflectionFrame = g.frame;
}

} // namespace bd::engine::vis
