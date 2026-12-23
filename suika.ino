/*
 * NEON SUIKA - CoreP4X 霓虹合成大西瓜
 * ---------------------------------------------------------------------------
 * 硬件 : M5Stack CoreP4X (ESP32-P4, 480x480 多点触控)
 * 玩法 : 拖动瞄准，松手投放水果；同级水果碰撞合成，一路合成到西瓜。
 *        11 级水果、圆形物理堆叠、连锁粒子、分数与最高分 NVS 持久化。
 * 视觉 : 渐变星空、霓虹容器、水果高光/表情/叶子、合成爆发、分数飘字
 * 音频 : 仅音效（投放/合成/连锁/结束），无背景音乐。
 *
 * 串口 115200 命令:
 *   help | info | new | drop <x> | spawn <lv> <x> <y> | step <frames>
 *   test | sound <0|1> | vol <0-255> | tone <freq> | reset
 *
 * 编译: arduino-cli compile --fqbn m5stack:esp32:m5stack_corep4x
 * 依赖: M5Stack 板卡包 >= 3.3.10, M5Unified >= 0.3.1, M5GFX >= 0.3.1
 */

#include <M5Unified.h>
#include <M5GFX.h>
#include <Preferences.h>
#include <math.h>
#include <string.h>

struct Note { uint16_t freq; uint16_t ms; };  // freq=0 表示停顿

// ---------------- 布局与参数 ----------------
static constexpr int    W = 480, H = 480;
static constexpr float  PLAY_L = 24.0f, PLAY_R = 456.0f;
static constexpr float  PLAY_T = 64.0f, PLAY_B = 456.0f;
static constexpr float  SPAWN_Y = 98.0f;
static constexpr float  GAME_OVER_Y = 126.0f;
static constexpr uint32_t FRAME_MS = 16;      // ~60fps
static constexpr int    MAX_FRUITS = 80;
static constexpr int    MAX_LEVEL = 10;       // 0..10，10=西瓜
static constexpr float  GRAVITY = 1250.0f;    // px/s^2
static constexpr float  REST = 0.05f;         // 高速碰撞才有轻微弹性
static constexpr float  WALL_REST = 0.08f;
static constexpr float  BOUNCE_THRESHOLD = 90.0f;  // 低于此速度不反弹，消除堆叠抖动
static constexpr float  PENETRATION_SLOP = 0.35f;  // 允许极小重叠，避免位置反复弹跳
static constexpr float  POS_PERCENT = 0.45f;       // 每次迭代只修正部分穿透
static constexpr float  PAIR_FRICTION = 0.22f;   // 水果间切向摩擦（冲量比例）
static constexpr float  GROUND_FRICTION = 0.9985f;// 地面滚动阻力（每 120Hz 子步，真实水果滚得远）
static constexpr float  AIR_DRAG = 0.9998f;       // 空气阻力（每子步）
static constexpr float  STOP_EPS = 2.0f;          // 低于此速度直接归零，消除静止抖动
static constexpr float  MAX_SPEED = 900.0f;
static constexpr float  ROLL_TAU  = 0.045f;  // 角速度跟随线速度的时间常数（更快耦合）
static constexpr float  MAX_OMEGA = 14.0f;   // 打滑上限 ~2.2 转/秒，允许真实滚动感
static constexpr uint32_t DROP_COOLDOWN = 420;

static constexpr float RADII[11] = {12, 16, 21, 27, 34, 42, 51, 61, 72, 84, 96};
static constexpr int   SCORES[11] = {10, 20, 40, 80, 140, 220, 320, 450, 600, 800, 1200};

// ---------------- 类型 ----------------
enum class SuikaState : uint8_t { Ready, Playing, Over };

struct Fruit {
  float x, y, vx, vy;
  uint8_t level;
  float r;
  float angle;      // 滚动角度（弧度）
  float omega;      // 当前角速度（rad/s），由无滑动滚动约束驱动
  bool alive;
  uint32_t age;
  uint8_t mergeLock;
};

struct Particle { float x, y, vx, vy; uint16_t col; uint8_t life, maxLife; };
struct Pop { float x, y; int val; uint8_t life; };
struct UiRect { int x, y, w, h; };

static const UiRect R_RETRY = {104, 306, 272, 56};

struct FruitColor { uint16_t base, dark, light, leaf; };

// ---------------- 全局状态 ----------------
static M5Canvas canvas(&M5.Display);  // 离屏缓冲：整帧绘制完再一次性刷屏，避免撕裂闪烁
static Preferences prefs;

static SuikaState state = SuikaState::Ready;
static Fruit fruits[MAX_FRUITS];
static Particle parts[100];
static Pop pops[20];
static uint8_t partHead = 0, popHead = 0;

static int score = 0, best = 0;
static uint8_t nextLevel = 0;
static float aimX = W / 2.0f;
static uint32_t bootAt = 0, nextDropAt = 0, overMs = 0, tStart = 0;
static uint16_t loopCostX10 = 0;  // 平滑后的单帧处理耗时（x10 ms）
static uint16_t physCostX10 = 0, bgCostX10 = 0, drawCostX10 = 0;
static bool wasTouched = false;
static uint32_t rngState = 1;

// 音频（仅音效，无背景音乐）
static bool soundOn = true;
static const Note *fxSeq = nullptr;
static uint8_t fxLen = 0, fxIdx = 0;
static uint32_t tNextFx = 0;
static constexpr int CH_FX = 1;
static uint32_t lastBadAt = 0;

// 颜色
static uint16_t C_BG_TOP, C_BG_BOT, C_PANEL, C_FIELD, C_GRID, C_BORDER;
static uint16_t C_CYAN, C_AMBER, C_TEXT, C_DIM, C_WHITE, C_FACE, C_STEM, C_LINE;
static FruitColor FC[11];

// ---------------- 工具 ----------------
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static uint16_t mix565(uint16_t a, uint16_t b, float t) {
  t = clampf(t, 0.0f, 1.0f);
  int ar = (a >> 11) & 31, ag = (a >> 5) & 63, ab = a & 31;
  int br = (b >> 11) & 31, bg = (b >> 5) & 63, bb = b & 31;
  int r  = ar + (int)((br - ar) * t);
  int g  = ag + (int)((bg - ag) * t);
  int bl = ab + (int)((bb - ab) * t);
  return (uint16_t)((r << 11) | (g << 5) | bl);
}

static uint32_t rnd32() {
  rngState ^= rngState << 13;
  rngState ^= rngState >> 17;
  rngState ^= rngState << 5;
  return rngState;
}

static bool pointInRect(int x, int y, const UiRect &r) {
  return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static float radiusOf(int lv) { return RADII[constrain(lv, 0, MAX_LEVEL)]; }

static void clampAim() {
  float r = radiusOf(nextLevel);
  aimX = clampf(aimX, PLAY_L + r + 3.0f, PLAY_R - r - 3.0f);
}

// ---------------- 音效 ----------------
static const Note DROP_FX[]  = { {190, 55}, {110, 70} };
static const Note MERGE_A[]  = { {523, 60}, {784, 90} };
static const Note MERGE_B[]  = { {659, 60}, {988, 90} };
static const Note CHAIN_FX[] = { {784, 55}, {1047, 60}, {1319, 110} };
static const Note OVER_FX[]  = { {392, 130}, {330, 140}, {262, 260} };
static const Note START_FX[] = { {880, 70}, {1175, 110} };
static const Note BAD_FX[]   = { {140, 80}, {90, 120} };

static void playFx(const Note *s, uint8_t len) {
  fxSeq = s; fxLen = len; fxIdx = 0; tNextFx = millis();
}

static void sfxDrop()  { if (soundOn) playFx(DROP_FX, sizeof(DROP_FX)/sizeof(DROP_FX[0])); }
static void sfxStart() { if (soundOn) playFx(START_FX, sizeof(START_FX)/sizeof(START_FX[0])); }
static void sfxOver()  { if (soundOn) playFx(OVER_FX, sizeof(OVER_FX)/sizeof(OVER_FX[0])); }
static void sfxMerge(int lv) {
  if (!soundOn) return;
  if (lv >= 8) playFx(CHAIN_FX, sizeof(CHAIN_FX)/sizeof(CHAIN_FX[0]));
  else if (lv & 1) playFx(MERGE_B, sizeof(MERGE_B)/sizeof(MERGE_B[0]));
  else playFx(MERGE_A, sizeof(MERGE_A)/sizeof(MERGE_A[0]));
}
static void sfxBad() {
  if (!soundOn || millis() - lastBadAt < 180) return;
  lastBadAt = millis();
  playFx(BAD_FX, sizeof(BAD_FX)/sizeof(BAD_FX[0]));
}
static void sfxTone(int f, uint32_t ms) { if (soundOn) M5.Speaker.tone(f, ms, CH_FX); }

static void updateAudio(uint32_t now) {
  if (!soundOn) return;
  if (fxSeq && now >= tNextFx) {
    if (fxIdx >= fxLen) fxSeq = nullptr;
    else {
      Note n = fxSeq[fxIdx++];
      if (n.freq) M5.Speaker.tone(n.freq, n.ms, CH_FX, true);
      else M5.Speaker.stop(CH_FX);
      tNextFx = now + n.ms + 15;
    }
  }
}

// ---------------- 特效 ----------------
static void spawnParticles(float x, float y, uint16_t col, int n, float spd) {
  for (int i = 0; i < n; ++i) {
    float a = (float)(rnd32() % 360) * 0.0174533f;
    float s = spd * (0.35f + (float)(rnd32() % 100) / 100.0f);
    Particle &p = parts[partHead];
    p.x = x; p.y = y;
    p.vx = cosf(a) * s; p.vy = sinf(a) * s;
    p.col = col;
    p.maxLife = 28 + (uint8_t)(rnd32() % 28);
    p.life = p.maxLife;
    partHead = (partHead + 1) % 100;
  }
}

static void addPop(float x, float y, int val) {
  Pop &p = pops[popHead];
  p.x = x; p.y = y; p.val = val; p.life = 46;
  popHead = (popHead + 1) % 20;
}

static void updateEffects() {
  for (int i = 0; i < 100; ++i) {
    Particle &p = parts[i];
    if (!p.life) continue;
    p.x += p.vx / 60.0f; p.y += p.vy / 60.0f;
    p.vx *= 0.94f; p.vy = p.vy * 0.94f + 26.0f / 60.0f;
    --p.life;
  }
  for (int i = 0; i < 20; ++i) {
    Pop &p = pops[i];
    if (!p.life) continue;
    p.y -= 0.7f;
    --p.life;
  }
}

// ---------------- 游戏逻辑 ----------------
static void loadBest() {
  prefs.begin("neonsuika", true);
  best = prefs.getInt("best", 0);
  prefs.end();
}

static void saveBest() {
  prefs.begin("neonsuika", false);
  prefs.putInt("best", best);
  prefs.end();
}

static void resetBest() {
  prefs.begin("neonsuika", false);
  prefs.clear();
  prefs.end();
  best = 0;
}

static int spawnFruit(int lv, float x, float y) {
  lv = constrain(lv, 0, MAX_LEVEL);
  for (int i = 0; i < MAX_FRUITS; ++i) {
    if (!fruits[i].alive) {
      fruits[i].x = x; fruits[i].y = y;
      fruits[i].vx = 0; fruits[i].vy = 0;
      fruits[i].level = (uint8_t)lv;
      fruits[i].r = radiusOf(lv);
      fruits[i].angle = 0.0f;
      fruits[i].omega = 0.0f;
      fruits[i].alive = true;
      fruits[i].age = 0;
      fruits[i].mergeLock = 0;
      return i;
    }
  }
  return -1;
}

static void clearFruits() {
  for (int i = 0; i < MAX_FRUITS; ++i) fruits[i].alive = false;
  memset(parts, 0, sizeof(parts));
  memset(pops, 0, sizeof(pops));
  partHead = popHead = 0;
}

static void resetGame(bool toReady) {
  clearFruits();
  score = 0;
  overMs = 0;
  nextLevel = (uint8_t)(rnd32() % 5);
  aimX = W / 2.0f;
  clampAim();
  nextDropAt = millis() + (toReady ? 0 : 250);
  tStart = millis();
  state = toReady ? SuikaState::Ready : SuikaState::Playing;
}

static bool dropFruit(float x, bool force = false) {
  if (state != SuikaState::Playing) return false;
  if (!force && millis() < nextDropAt) { sfxBad(); return false; }
  clampAim();
  float r = radiusOf(nextLevel);
  x = clampf(x, PLAY_L + r + 2.0f, PLAY_R - r - 2.0f);
  int idx = spawnFruit(nextLevel, x, SPAWN_Y);
  if (idx < 0) { sfxBad(); return false; }
  fruits[idx].vy = 30.0f;
  nextLevel = (uint8_t)(rnd32() % 5);
  clampAim();
  nextDropAt = millis() + DROP_COOLDOWN;
  sfxDrop();
  return true;
}

static void resolvePair(Fruit &a, Fruit &b) {
  float dx = b.x - a.x, dy = b.y - a.y;
  float d2 = dx*dx + dy*dy;
  float minD = a.r + b.r;
  if (d2 >= minD * minD) return;

  float d = sqrtf(d2);
  float nx, ny;
  if (d < 0.001f) {
    nx = 1.0f; ny = 0.0f;
  } else {
    nx = dx / d; ny = dy / d;
  }
  float overlap = minD - d;
  float ma = a.r * a.r;
  float mb = b.r * b.r;
  float invA = 1.0f / ma, invB = 1.0f / mb, invSum = invA + invB;

  float corr = fmaxf(overlap - PENETRATION_SLOP, 0.0f) * POS_PERCENT;
  a.x -= nx * corr * (invA / invSum);
  a.y -= ny * corr * (invA / invSum);
  b.x += nx * corr * (invB / invSum);
  b.y += ny * corr * (invB / invSum);

  float rvx = b.vx - a.vx, rvy = b.vy - a.vy;
  float vn = rvx * nx + rvy * ny;
  if (vn < 0) {
    // 堆叠时的小幅相对速度不反弹，只有真正撞上来才保留一点弹性
    float e = (-vn > BOUNCE_THRESHOLD) ? REST : 0.0f;
    float j = -(1.0f + e) * vn / invSum;
    a.vx -= j * invA * nx; a.vy -= j * invA * ny;
    b.vx += j * invB * nx; b.vy += j * invB * ny;
  }
  float tx = -ny, ty = nx;
  float vt = rvx * tx + rvy * ty;
  float jt = -vt * PAIR_FRICTION / invSum;
  a.vx -= jt * invA * tx; a.vy -= jt * invA * ty;
  b.vx += jt * invB * tx; b.vy += jt * invB * ty;
}

// applyResponse=false 时只做位置约束，避免每次碰撞迭代重复施加摩擦/弹性导致发黏
static void resolveWalls(Fruit &f, bool applyResponse) {
  float r = f.r;
  if (f.x - r < PLAY_L) {
    f.x = PLAY_L + r;
    if (applyResponse && f.vx < 0)
      f.vx = (-f.vx > BOUNCE_THRESHOLD) ? -f.vx * WALL_REST : 0.0f;
  }
  if (f.x + r > PLAY_R) {
    f.x = PLAY_R - r;
    if (applyResponse && f.vx > 0)
      f.vx = (f.vx > BOUNCE_THRESHOLD) ? -f.vx * WALL_REST : 0.0f;
  }
  if (f.y - r < PLAY_T) {
    f.y = PLAY_T + r;
    if (applyResponse && f.vy < 0)
      f.vy = (-f.vy > BOUNCE_THRESHOLD) ? -f.vy * WALL_REST : 0.0f;
  }
  if (f.y + r > PLAY_B) {
    f.y = PLAY_B - r;
    if (applyResponse) {
      if (f.vy > 0)
        f.vy = (f.vy > BOUNCE_THRESHOLD) ? -f.vy * WALL_REST : 0.0f;
      f.vx *= GROUND_FRICTION;
      if (fabsf(f.vx) < STOP_EPS) f.vx = 0.0f;
    }
  }
}

static void mergePair(int i, int j) {
  Fruit &a = fruits[i], &b = fruits[j];
  int lv = a.level;
  float mx = (a.x + b.x) * 0.5f;
  float my = (a.y + b.y) * 0.5f;
  float mvx = (a.vx + b.vx) * 0.28f;
  float mvy = (a.vy + b.vy) * 0.28f - 34.0f;
  uint16_t col = FC[lv].base;

  spawnParticles(mx, my, col, 16 + lv * 2, 80.0f + lv * 9.0f);
  a.alive = false;

  if (lv >= MAX_LEVEL) {
    b.alive = false;
    score += 2000;
    addPop(mx, my, 2000);
    sfxMerge(MAX_LEVEL);
    return;
  }

  int newLv = lv + 1;
  b.level = (uint8_t)newLv;
  b.r = radiusOf(newLv);
  b.angle = (a.angle + b.angle) * 0.5f;
  b.omega = (a.omega + b.omega) * 0.5f;
  b.x = mx; b.y = my; b.vx = mvx; b.vy = mvy;
  b.age = 0; b.mergeLock = 8;
  score += SCORES[newLv];
  addPop(mx, my, SCORES[newLv]);
  sfxMerge(newLv);
}

static void doMerges() {
  for (int i = 0; i < MAX_FRUITS; ++i) {
    if (!fruits[i].alive || fruits[i].mergeLock) continue;
    for (int j = i + 1; j < MAX_FRUITS; ++j) {
      if (!fruits[j].alive || fruits[j].mergeLock) continue;
      if (fruits[i].level != fruits[j].level) continue;
      float dx = fruits[i].x - fruits[j].x;
      float dy = fruits[i].y - fruits[j].y;
      // 用略大于半径和的阈值：刚接触即合成，避免被碰撞分离后错过
      float minD = fruits[i].r + fruits[j].r + 0.5f;
      if (dx * dx + dy * dy < minD * minD) {
        mergePair(i, j);
        break;
      }
    }
  }
}

static void physicsStep(float dt) {
  // 积分
  for (int i = 0; i < MAX_FRUITS; ++i) {
    Fruit &f = fruits[i];
    if (!f.alive) continue;
    f.vy += GRAVITY * dt;
    f.vx *= AIR_DRAG;
    // 无滑动滚动约束：omega = v/r。线速度由碰撞/重力决定，角速度平滑跟随，
    // 并加打滑上限模拟摩擦饱和（小水果不会因半径小而疯狂旋转）
    float targetOmega = clampf(f.vx / fmaxf(1.0f, f.r), -MAX_OMEGA, MAX_OMEGA);
    float blend = 1.0f - expf(-dt / ROLL_TAU);
    f.omega += (targetOmega - f.omega) * blend;
    f.angle += f.omega * dt;
    if (f.angle > 6.2831853f) f.angle -= 6.2831853f;
    else if (f.angle < -6.2831853f) f.angle += 6.2831853f;
    float sp = sqrtf(f.vx*f.vx + f.vy*f.vy);
    if (sp > MAX_SPEED) { f.vx = f.vx / sp * MAX_SPEED; f.vy = f.vy / sp * MAX_SPEED; }
    f.x += f.vx * dt;
    f.y += f.vy * dt;
    f.age += (uint32_t)(dt * 1000.0f);
    if (f.mergeLock) --f.mergeLock;
    resolveWalls(f, true);
  }

  doMerges();  // 先合成，避免同级水果被碰撞分离后错过

  // 碰撞迭代：只做位置约束，摩擦/弹性留到迭代结束后统一施加
  for (int iter = 0; iter < 5; ++iter) {
    for (int i = 0; i < MAX_FRUITS; ++i) {
      if (!fruits[i].alive) continue;
      for (int j = i + 1; j < MAX_FRUITS; ++j) {
        if (!fruits[j].alive) continue;
        resolvePair(fruits[i], fruits[j]);
      }
    }
    for (int i = 0; i < MAX_FRUITS; ++i)
      if (fruits[i].alive) resolveWalls(fruits[i], false);
  }
  // 每个子步只施加一次墙面响应，避免摩擦被重复乘很多次
  for (int i = 0; i < MAX_FRUITS; ++i)
    if (fruits[i].alive) resolveWalls(fruits[i], true);

  // 接触即合成；碰撞后再检查一次，避免链式合成被拖到下一帧
  doMerges();

  // 结束判定：已有水果长时间越过警戒线
  bool danger = false;
  for (int i = 0; i < MAX_FRUITS; ++i) {
    Fruit &f = fruits[i];
    if (!f.alive || f.age < 1400) continue;
    if (f.y - f.r < GAME_OVER_Y) { danger = true; break; }
  }
  if (danger) overMs += (uint32_t)(dt * 1000.0f);
  else overMs = 0;

  if (state == SuikaState::Playing && overMs > 1300) {
    state = SuikaState::Over;
    if (score > best) { best = score; saveBest(); }
    sfxOver();
  }
}

// ---------------- 绘制 ----------------
static void drawBackdrop() {
  // 8px 色带批量填充：480 次调用降到 60 次，渐变观感基本不变
  static constexpr int BAND = 8;
  for (int y = 0; y < H; y += BAND) {
    int bh = (H - y < BAND) ? (H - y) : BAND;
    canvas.fillRect(0, y, W, bh, mix565(C_BG_TOP, C_BG_BOT, (float)y / (H - 1)));
  }

  uint32_t s = 0x13579BDFu;
  for (int i = 0; i < 36; ++i) {
    s ^= s << 13; s ^= s >> 17; s ^= s << 5; int x = (int)(s % W);
    s ^= s << 13; s ^= s >> 17; s ^= s << 5; int y = (int)(s % H);
    canvas.fillCircle(x, y, 1, mix565(C_BG_BOT, C_CYAN, 0.25f));
  }

  // 只填充容器边框条，避免整块 448x406 被随后场地色覆盖（省约 18 万像素写入）
  canvas.fillRect(16, 58, 448, 6, C_PANEL);
  canvas.fillRect(16, 456, 448, 8, C_PANEL);
  canvas.fillRect(16, 64, 8, 392, C_PANEL);
  canvas.fillRect(456, 64, 8, 392, C_PANEL);
  canvas.drawRoundRect(16, 58, 448, 406, 14, mix565(C_BG_BOT, C_CYAN, 0.32f));
  canvas.fillRect((int)PLAY_L, (int)PLAY_T, (int)(PLAY_R - PLAY_L), (int)(PLAY_B - PLAY_T), C_FIELD);
  canvas.drawRect((int)PLAY_L, (int)PLAY_T, (int)(PLAY_R - PLAY_L), (int)(PLAY_B - PLAY_T), C_BORDER);

  for (int x = (int)PLAY_L + 36; x < (int)PLAY_R; x += 36)
    canvas.drawFastVLine(x, (int)PLAY_T + 4, (int)(PLAY_B - PLAY_T - 8), C_GRID);
  for (int y = (int)PLAY_T + 36; y < (int)PLAY_B; y += 36)
    canvas.drawFastHLine((int)PLAY_L + 4, y, (int)(PLAY_R - PLAY_L - 8), C_GRID);

  for (int x = (int)PLAY_L + 6; x < (int)PLAY_R - 6; x += 18)
    canvas.drawFastHLine(x, (int)GAME_OVER_Y, 9, mix565(C_BG_BOT, C_AMBER, 0.65f));
}

// 绕果心旋转局部偏移；水果滚动时轮廓与纹理一起转
static inline void rotPt(float cx, float cy, float dx, float dy, float a, int &ox, int &oy) {
  float ca = cosf(a), sa = sinf(a);
  ox = (int)(cx + dx * ca - dy * sa);
  oy = (int)(cy + dx * sa + dy * ca);
}

static inline void rotLine(LovyanGFX &g, float cx, float cy,
                           float dx1, float dy1, float dx2, float dy2,
                           float a, uint16_t col) {
  int x1, y1, x2, y2;
  rotPt(cx, cy, dx1, dy1, a, x1, y1);
  rotPt(cx, cy, dx2, dy2, a, x2, y2);
  g.drawLine(x1, y1, x2, y2, col);
}

// 旋转椭圆扫描线填充：轴对齐椭圆旋转任意角度后，逐行解二次方程求左右边界
static void fillRotEllipse(LovyanGFX &g, float cx, float cy,
                           float rx, float ry, float ang, uint16_t col) {
  if (rx < 1.0f || ry < 1.0f) return;
  float ca = cosf(ang), sa = sinf(ang);
  float ca2 = ca*ca, sa2 = sa*sa;
  float invRx2 = 1.0f/(rx*rx), invRy2 = 1.0f/(ry*ry);
  float A = ca2*invRx2 + sa2*invRy2;
  float dCoef = (invRx2 - invRy2) * 2.0f * sa * ca;
  float yMin = -rx*fabsf(sa) - ry*fabsf(ca);
  float yMax = -yMin;
  int y0 = (int)floorf(cy + yMin), y1 = (int)ceilf(cy + yMax);
  if (y0 < 0) y0 = 0;
  if (y1 >= H) y1 = H-1;
  g.setColor(col);
  for (int y = y0; y <= y1; ++y) {
    float Y = (float)y - cy;
    float C = Y*Y*(sa2*invRx2 + ca2*invRy2) - 1.0f;
    float D = dCoef*Y*dCoef*Y - 4.0f*A*C;
    if (D < 0.0f) continue;
    float sq = sqrtf(D);
    float xl = (-dCoef*Y - sq) / (2.0f*A);
    float xr = (-dCoef*Y + sq) / (2.0f*A);
    int x0 = (int)ceilf(cx + xl), x1b = (int)floorf(cx + xr);
    if (x1b < x0) continue;
    if (x0 < 0) x0 = 0;
    if (x1b >= W) x1b = W-1;
    if (x1b >= x0) g.drawFastHLine(x0, y, x1b - x0 + 1, col);
  }
}

static void drawFruitShape(LovyanGFX &g, int lv, float fx, float fy, float fr, float ang) {
  lv = constrain(lv, 0, MAX_LEVEL);
  FruitColor c = FC[lv];
  float x = fx, y = fy, r = fr;
  if (r < 2) return;
  uint16_t dark = c.dark, base = c.base, light = c.light;
  uint16_t shade = mix565(dark, base, 0.45f);
  uint16_t glow  = mix565(base, C_WHITE, 0.55f);

  // 影子与光晕
  g.fillCircle((int)x + 2, (int)y + 3, (int)r, mix565(C_BG_BOT, dark, 0.72f));
  if (lv >= 7) {
    g.drawCircle((int)x, (int)y, (int)r + 4, mix565(C_BG_BOT, light, 0.30f));
    g.drawCircle((int)x, (int)y, (int)r + 2, mix565(C_BG_BOT, light, 0.45f));
  }

  // ---- 各水果独特轮廓：旋转椭圆 / 圆斑组合 ----
  switch (lv) {
    case 0: { // 樱桃：圆润果实，略偏心
      fillRotEllipse(g, x, y+0.05f*r, 0.92f*r, 0.92f*r, ang, dark);
      fillRotEllipse(g, x-0.04f*r, y+0.01f*r, 0.85f*r, 0.85f*r, ang, base);
      fillRotEllipse(g, x-0.22f*r, y-0.22f*r, 0.30f*r, 0.24f*r, ang, shade);
      break; }
    case 1: { // 草莓：上宽下尖的倒锥（三层圆斑从大到小）
      fillRotEllipse(g, x, y-0.30f*r, 0.98f*r, 0.62f*r, ang, dark);
      fillRotEllipse(g, x, y-0.28f*r, 0.90f*r, 0.55f*r, ang, base);
      fillRotEllipse(g, x, y+0.08f*r, 0.70f*r, 0.52f*r, ang, base);
      fillRotEllipse(g, x, y+0.44f*r, 0.40f*r, 0.38f*r, ang, shade);
      break; }
    case 2: { // 葡萄：倒三角串的小球
      static const float gx[7] = {-0.45f, 0.45f, -0.30f, 0.30f, -0.15f, 0.15f, 0.0f};
      static const float gy[7] = {-0.40f,-0.40f, -0.05f, -0.05f,  0.32f,  0.32f, 0.66f};
      int sr = (int)fmaxf(2, 0.34f*r);
      for (int i = 0; i < 7; ++i) {
        int px, py; rotPt(x, y, gx[i]*r, gy[i]*r, ang, px, py);
        g.fillCircle(px, py, sr+1, dark);
        g.fillCircle(px-1, py-1, sr, (i<2)?light:base);
      }
      break; }
    case 3: { // 丑橘：扁圆 + 顶部凸起
      fillRotEllipse(g, x, y+0.06f*r, 1.02f*r, 0.86f*r, ang, dark);
      fillRotEllipse(g, x, y+0.04f*r, 0.95f*r, 0.79f*r, ang, base);
      int px,py; rotPt(x,y,0,-0.66f*r,ang,px,py);
      g.fillCircle(px,py,(int)fmaxf(2,0.26f*r),shade);
      break; }
    case 4: { // 橙子：略扁的圆 + 果蒂
      fillRotEllipse(g, x, y, 0.98f*r, 0.94f*r, ang, dark);
      fillRotEllipse(g, x, y, 0.91f*r, 0.87f*r, ang, base);
      break; }
    case 5: { // 苹果：上宽下窄，顶部双瓣心形
      fillRotEllipse(g, x-0.24f*r, y-0.10f*r, 0.70f*r, 0.85f*r, ang, dark);
      fillRotEllipse(g, x+0.24f*r, y-0.10f*r, 0.70f*r, 0.85f*r, ang, dark);
      fillRotEllipse(g, x, y+0.28f*r, 0.82f*r, 0.68f*r, ang, dark);
      fillRotEllipse(g, x-0.24f*r, y-0.12f*r, 0.64f*r, 0.78f*r, ang, base);
      fillRotEllipse(g, x+0.24f*r, y-0.12f*r, 0.64f*r, 0.78f*r, ang, base);
      fillRotEllipse(g, x, y+0.28f*r, 0.76f*r, 0.61f*r, ang, base);
      break; }
    case 6: { // 梨：上小下大的葫芦形
      fillRotEllipse(g, x, y+0.28f*r, 0.90f*r, 0.72f*r, ang, dark);
      fillRotEllipse(g, x, y-0.42f*r, 0.54f*r, 0.52f*r, ang, dark);
      fillRotEllipse(g, x, y+0.26f*r, 0.83f*r, 0.65f*r, ang, base);
      fillRotEllipse(g, x, y-0.44f*r, 0.47f*r, 0.45f*r, ang, base);
      break; }
    case 7: { // 桃：心形双瓣（上宽下尖）+ 顶端凹 + 底部收窄
      // 左右两大瓣，偏移拉开形成心形上缘
      fillRotEllipse(g, x-0.34f*r, y-0.14f*r, 0.68f*r, 0.72f*r, ang, dark);
      fillRotEllipse(g, x+0.34f*r, y-0.14f*r, 0.68f*r, 0.72f*r, ang, dark);
      fillRotEllipse(g, x, y+0.42f*r, 0.52f*r, 0.44f*r, ang, dark);
      fillRotEllipse(g, x-0.34f*r, y-0.16f*r, 0.62f*r, 0.66f*r, ang, base);
      fillRotEllipse(g, x+0.34f*r, y-0.16f*r, 0.62f*r, 0.66f*r, ang, base);
      fillRotEllipse(g, x, y+0.40f*r, 0.47f*r, 0.39f*r, ang, base);
      // 顶部凹口（两瓣之间）
      { int px,py; rotPt(x,y,0,-0.52f*r,ang,px,py);
        g.fillCircle(px,py,(int)fmaxf(2,0.10f*r),mix565(base,light,0.25f)); }
      break; }
    case 8: { // 菠萝：竖长椭圆
      fillRotEllipse(g, x, y, 0.76f*r, 1.02f*r, ang, dark);
      fillRotEllipse(g, x, y, 0.69f*r, 0.95f*r, ang, base);
      break; }
    case 9: { // 哈密瓜：横长椭圆
      fillRotEllipse(g, x, y, 1.02f*r, 0.84f*r, ang, dark);
      fillRotEllipse(g, x, y, 0.95f*r, 0.77f*r, ang, base);
      break; }
    case 10: { // 西瓜：大横椭圆
      fillRotEllipse(g, x, y, 1.0f*r, 0.94f*r, ang, dark);
      fillRotEllipse(g, x, y, 0.93f*r, 0.87f*r, ang, base);
      break; }
  }

  // ---- 纹理细节（随果体旋转）----
  switch (lv) {
    case 0: { // 樱桃高光
      int px,py; rotPt(x,y,-0.30f*r,-0.32f*r,ang,px,py);
      g.fillCircle(px,py,(int)fmaxf(2,0.16f*r),glow);
      break; }
    case 1: { // 草莓籽
      static const float sd[12][2] = {
        {-0.55f,-0.20f},{0.55f,-0.20f},{-0.30f,-0.05f},{0.30f,-0.05f},
        {-0.62f, 0.05f},{0.62f, 0.05f},{-0.20f, 0.22f},{0.20f, 0.22f},
        {-0.40f, 0.35f},{0.40f, 0.35f},{0, 0.12f},{0, 0.48f}
      };
      uint16_t sc = mix565(light, C_AMBER, 0.45f);
      for (int i = 0; i < 12; ++i) {
        int px,py; rotPt(x,y,sd[i][0]*r,sd[i][1]*r,ang,px,py);
        g.fillCircle(px,py,(int)fmaxf(1,0.055f*r),sc);
      }
      break; }
    case 2: break; // 葡萄本身由小球组成
    case 3: { // 丑橘顶部小叶
      rotLine(g,x,y,0,-0.84f*r,0.22f*r,-1.04f*r,ang,C_STEM);
      int px,py; rotPt(x,y,0.32f*r,-1.06f*r,ang,px,py);
      g.fillCircle(px,py,(int)fmaxf(2,0.16f*r),c.leaf);
      break; }
    case 4: { // 橙子果蒂星
      uint16_t col=mix565(base,C_WHITE,0.35f);
      rotLine(g,x,y,-0.20f*r,-0.62f*r,0.20f*r,-0.62f*r,ang,col);
      rotLine(g,x,y,0,-0.76f*r,0,-0.48f*r,ang,col);
      rotLine(g,x,y,-0.20f*r,-0.76f*r,0.20f*r,-0.48f*r,ang,col);
      rotLine(g,x,y,0.20f*r,-0.76f*r,-0.20f*r,-0.48f*r,ang,col);
      break; }
    case 5: { // 苹果顶部凹口
      uint16_t dim=mix565(dark,base,0.35f);
      for (int sgn=-1; sgn<=1; sgn+=2) {
        int px,py; rotPt(x,y,sgn*0.16f*r,-0.70f*r,ang,px,py);
        g.fillCircle(px,py,(int)fmaxf(2,0.15f*r),dim);
      }
      break; }
    case 6: break;
    case 7: // 桃中缝
      rotLine(g,x,y,0,-0.48f*r,0,0.60f*r,ang,mix565(dark,base,0.32f));
      break;
    case 8: { // 菠萝菱格
      uint16_t ln=mix565(dark,base,0.40f);
      for (int k=-2;k<=2;++k) {
        float ox=k*0.28f*r;
        rotLine(g,x,y,ox-0.24f*r,-0.66f*r,ox+0.24f*r,0.66f*r,ang,ln);
        rotLine(g,x,y,ox+0.24f*r,-0.66f*r,ox-0.24f*r,0.66f*r,ang,ln);
      }
      break; }
    case 9: { // 哈密瓜网纹
      uint16_t ln=mix565(base,C_WHITE,0.40f);
      for (int k=-1;k<=1;++k) {
        float ox=k*0.44f*r;
        rotLine(g,x,y,ox-0.26f*r,-0.62f*r,ox+0.26f*r,0.62f*r,ang,ln);
        rotLine(g,x,y,ox+0.26f*r,-0.62f*r,ox-0.26f*r,0.62f*r,ang,ln);
      }
      break; }
    case 10: { // 西瓜条纹
      uint16_t st=mix565(dark,C_FACE,0.35f);
      for (int k=-2;k<=2;++k) {
        float ox=k*0.34f*r;
        rotLine(g,x,y,ox,-0.86f*r,ox,0.86f*r,ang,st);
      }
      break; }
  }

  // 小水果表情（随滚动转）
  if (lv <= 4 && lv != 2) {
    int er = r < 10 ? 2 : (int)(r*0.085f);
    int ex = (int)(0.26f*r), ey = (int)(0.10f*r);
    int px,py;
    rotPt(x,y,-ex,ey,ang,px,py); g.fillCircle(px,py,er,C_FACE);
    rotPt(x,y, ex,ey,ang,px,py); g.fillCircle(px,py,er,C_FACE);
    rotPt(x,y,-ex-er/3,ey-er/3,ang,px,py); g.fillCircle(px,py,fmaxf(1,er/3),C_WHITE);
    rotPt(x,y, ex-er/3,ey-er/3,ang,px,py); g.fillCircle(px,py,fmaxf(1,er/3),C_WHITE);
    int my=(int)(0.32f*r), mw=(int)(0.18f*r);
    rotLine(g,x,y,-mw,my,-mw/2,my+er/2,ang,C_FACE);
    rotLine(g,x,y,-mw/2,my+er/2,mw/2,my+er/2,ang,C_FACE);
    rotLine(g,x,y,mw/2,my+er/2,mw,my,ang,C_FACE);
  }

  // 高光
  { int hx,hy; rotPt(x,y,-0.30f*r,-0.34f*r,ang,hx,hy);
    g.fillCircle(hx,hy,(int)fmaxf(2,0.12f*r),glow); }

  // ---- 柄 / 叶冠 ----
  switch (lv) {
    case 0: // 樱桃长柄
      rotLine(g,x,y,0,-0.88f*r,0.55f*r,-1.62f*r,ang,C_STEM);
      { int px,py; rotPt(x,y,0.62f*r,-1.62f*r,ang,px,py);
        g.fillCircle(px,py,(int)fmaxf(2,0.22f*r),c.leaf); }
      break;
    case 1: // 草莓叶冠
      for (int i=-2;i<=2;++i) {
        int px,py; rotPt(x,y,i*0.22f*r,-0.94f*r,ang,px,py);
        g.fillCircle(px,py,(int)fmaxf(2,0.18f*r),c.leaf);
      }
      break;
    case 2: // 葡萄柄叶
      rotLine(g,x,y,0,-0.74f*r,0,-1.02f*r,ang,C_STEM);
      { int px,py; rotPt(x,y,0.20f*r,-1.04f*r,ang,px,py);
        g.fillCircle(px,py,(int)fmaxf(2,0.18f*r),c.leaf); }
      break;
    case 5: // 苹果柄叶
      rotLine(g,x,y,0,-0.90f*r,0.05f*r,-1.20f*r,ang,C_STEM);
      { int px,py; rotPt(x,y,0.24f*r,-1.18f*r,ang,px,py);
        g.fillCircle(px,py,(int)fmaxf(2,0.16f*r),c.leaf); }
      break;
    case 6: // 梨柄
      rotLine(g,x,y,0,-0.92f*r,0.06f*r,-1.18f*r,ang,C_STEM);
      break;
    case 7: // 桃叶
      rotLine(g,x,y,0,-0.84f*r,0.10f*r,-1.10f*r,ang,C_STEM);
      { int px,py; rotPt(x,y,0.26f*r,-1.10f*r,ang,px,py);
        g.fillCircle(px,py,(int)fmaxf(2,0.16f*r),c.leaf); }
      break;
    case 8: // 菠萝叶冠
      for (int i=-2;i<=2;++i) {
        rotLine(g,x,y,0,-0.98f*r,i*0.26f*r,-1.52f*r,ang,C_STEM);
        int px,py; rotPt(x,y,i*0.26f*r,-1.52f*r,ang,px,py);
        g.fillCircle(px,py,(int)fmaxf(2,0.13f*r),c.leaf);
      }
      break;
    case 10: // 西瓜卷须
      rotLine(g,x,y,0,-0.92f*r,0.10f*r,-1.16f*r,ang,C_STEM);
      { int px,py; rotPt(x,y,0.22f*r,-1.14f*r,ang,px,py);
        g.drawCircle(px,py,(int)fmaxf(2,0.10f*r),C_STEM); }
      break;
  }
}

static void drawAim(uint32_t t) {
  clampAim();
  float r = radiusOf(nextLevel);
  int x = (int)aimX;
  int y0 = (int)(SPAWN_Y + r + 4);
  for (int y = y0; y < (int)PLAY_B - 4; y += 14) {
    uint16_t col = mix565(C_BG_BOT, C_CYAN, millis() >= nextDropAt ? 0.55f : 0.20f);
    canvas.drawFastVLine(x, y, 6, col);
  }
  float bob = sinf((float)t * 0.006f) * 2.0f;
  drawFruitShape(canvas, nextLevel, aimX, SPAWN_Y + bob, r, 0.0f);
}

static void drawFruits() {
  int order[MAX_FRUITS], n = 0;
  for (int i = 0; i < MAX_FRUITS; ++i) if (fruits[i].alive) order[n++] = i;
  // 按 y 从小到大绘制，下面的水果压在上面
  for (int i = 1; i < n; ++i) {
    int key = order[i]; float ky = fruits[key].y;
    int j = i - 1;
    while (j >= 0 && fruits[order[j]].y > ky) { order[j+1] = order[j]; --j; }
    order[j+1] = key;
  }
  for (int i = 0; i < n; ++i) {
    Fruit &f = fruits[order[i]];
    drawFruitShape(canvas, f.level, f.x, f.y, f.r, f.angle);
  }
}

static void drawEffects() {
  for (int i = 0; i < 100; ++i) {
    Particle &p = parts[i];
    if (!p.life) continue;
    float f = (float)p.life / (float)p.maxLife;
    canvas.fillCircle((int)p.x, (int)p.y, (int)(1 + f * 2), mix565(C_FIELD, p.col, f));
  }
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextDatum(middle_center);
  for (int i = 0; i < 20; ++i) {
    Pop &p = pops[i];
    if (!p.life) continue;
    float f = (float)p.life / 46.0f;
    canvas.setTextColor(mix565(C_BG_BOT, C_AMBER, f));
    char s[16]; snprintf(s, sizeof(s), "+%d", p.val);
    canvas.drawString(s, (int)p.x, (int)p.y);
  }
}

static void drawHUD(uint32_t t) {
  (void)t;
  canvas.fillRect(0, 0, W, 58, mix565(C_BG_TOP, C_BG_BOT, 0.72f));
  canvas.drawFastHLine(0, 58, W, mix565(C_BG_BOT, C_CYAN, 0.38f));

  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextDatum(middle_left);
  canvas.setTextColor(C_CYAN);
  canvas.drawString("NEON SUIKA", 8, 15);

  canvas.setFont(&fonts::FreeSansBold18pt7b);
  canvas.setTextDatum(middle_center);
  canvas.setTextColor(C_TEXT);
  char s[24];
  snprintf(s, sizeof(s), "%d", score);
  canvas.drawString(s, 232, 20);

  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(C_DIM);
  snprintf(s, sizeof(s), "BEST %d", best);
  canvas.drawString(s, 332, 15);
  canvas.drawString("NEXT", 404, 15);
  drawFruitShape(canvas, nextLevel, 444, 40, 8, 0.0f);

  canvas.setTextDatum(middle_left);
  canvas.setTextColor(mix565(C_DIM, C_AMBER, 0.55f));
  canvas.drawString("TAP / DRAG TO DROP", 10, 470);
  canvas.setTextDatum(middle_right);
  canvas.setTextColor(C_DIM);
  snprintf(s, sizeof(s), "LV %d", nextLevel + 1);
  canvas.drawString(s, 470, 470);
}

static void drawReady(uint32_t t) {
  canvas.fillRect((int)PLAY_L, (int)PLAY_T, (int)(PLAY_R - PLAY_L), (int)(PLAY_B - PLAY_T),
                  mix565(C_BG_TOP, C_BG_BOT, 0.72f));
  canvas.fillRoundRect(40, 154, 400, 214, 16, mix565(C_BG_TOP, C_BG_BOT, 0.94f));
  canvas.drawRoundRect(40, 154, 400, 214, 16, mix565(C_BG_BOT, C_CYAN, 0.55f));

  canvas.setTextDatum(middle_center);
  canvas.setFont(&fonts::Orbitron_Light_24);
  canvas.setTextColor(C_CYAN);
  canvas.drawString("NEON SUIKA", W/2, 202);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(C_TEXT);
  canvas.drawString("MERGE FRUITS TO WATERMELON", W/2, 246);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(C_DIM);
  canvas.drawString("DRAG TO AIM  /  RELEASE TO DROP", W/2, 288);
  float pulse = 0.5f + 0.5f * sinf((float)t * 0.006f);
  canvas.setTextColor(mix565(C_DIM, C_AMBER, pulse));
  canvas.drawString("TAP TO START", W/2, 330);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(C_DIM);
  char s[32]; snprintf(s, sizeof(s), "BEST  %d", best);
  canvas.drawString(s, W/2, 356);
}

static void drawOver(uint32_t t) {
  (void)t;
  canvas.fillRect((int)PLAY_L, (int)PLAY_T, (int)(PLAY_R - PLAY_L), (int)(PLAY_B - PLAY_T),
                  mix565(C_BG_TOP, C_BG_BOT, 0.74f));
  canvas.fillRoundRect(36, 190, 408, 220, 16, mix565(C_BG_TOP, C_BG_BOT, 0.95f));
  canvas.drawRoundRect(36, 190, 408, 220, 16, mix565(C_BG_BOT, C_AMBER, 0.60f));

  canvas.setTextDatum(middle_center);
  canvas.setFont(&fonts::Orbitron_Light_24);
  canvas.setTextColor(C_AMBER);
  canvas.drawString("GAME OVER", W/2, 236);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(C_TEXT);
  char s[32]; snprintf(s, sizeof(s), "SCORE  %d", score);
  canvas.drawString(s, W/2, 278);
  snprintf(s, sizeof(s), "BEST   %d", best);
  canvas.setTextColor(C_DIM);
  canvas.drawString(s, W/2, 302);

  canvas.fillRoundRect(R_RETRY.x, R_RETRY.y, R_RETRY.w, R_RETRY.h, 10,
                       mix565(C_BG_TOP, C_CYAN, 0.22f));
  canvas.drawRoundRect(R_RETRY.x, R_RETRY.y, R_RETRY.w, R_RETRY.h, 10, C_CYAN);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(C_TEXT);
  canvas.drawString("PLAY AGAIN", W/2, R_RETRY.y + R_RETRY.h/2);
}

static void render(uint32_t t) {
  uint32_t r0 = millis();
  canvas.startWrite();
  drawBackdrop();
  uint32_t r1 = millis();
  if (state == SuikaState::Ready) {
    drawFruits();
    drawReady(t);
  } else {
    drawAim(t);
    drawFruits();
    drawEffects();
    drawHUD(t);
    if (state == SuikaState::Over) drawOver(t);
  }
  canvas.endWrite();
  canvas.pushSprite(0, 0);
  uint32_t r2 = millis();
  uint16_t bx = (uint16_t)((r1 - r0) * 10), dx = (uint16_t)((r2 - r1) * 10);
  bgCostX10   = bgCostX10   ? (uint16_t)((bgCostX10   * 9 + bx) / 10) : bx;
  drawCostX10 = drawCostX10 ? (uint16_t)((drawCostX10 * 9 + dx) / 10) : dx;
}

// ---------------- 输入 ----------------
static void handleTouch() {
  M5.update();
  bool touched = M5.Touch.getCount() > 0;
  int tx = -1, ty = -1;
  if (touched) {
    auto &d = M5.Touch.getDetail(0);
    tx = d.x; ty = d.y;
    aimX = (float)tx;
    clampAim();
  }

  // 松手投放；开机 900ms 内忽略，防插电误触
  if (!touched && wasTouched && millis() - bootAt > 900) {
    if (state == SuikaState::Ready) {
      state = SuikaState::Playing;
      nextDropAt = millis() + 180;
      tStart = millis();
      sfxStart();
    } else if (state == SuikaState::Over) {
      resetGame(false);
      sfxStart();
    } else if (state == SuikaState::Playing) {
      if (pointInRect(tx, ty, R_RETRY)) resetGame(false);
      else dropFruit(aimX);
    }
  }
  wasTouched = touched;
}

// ---------------- 串口 ----------------
static void printHelp() {
  Serial.println("[cmd] help | info | new | drop <x> | spawn <lv> <x> <y> | step <frames>");
  Serial.println("[cmd] test | overtest | finfo | shot <x> <y> <w> <h> | px <x> <y> | sound <0|1> | vol <0-255> | tone <freq> | reset");
  Serial.println("[tip] drop x = screen px 24..456; spawn lv=0..10, x/y=screen px");
}

static int aliveCount() {
  int n = 0;
  for (int i = 0; i < MAX_FRUITS; ++i) if (fruits[i].alive) ++n;
  return n;
}

static int maxLevel() {
  int m = -1;
  for (int i = 0; i < MAX_FRUITS; ++i) if (fruits[i].alive && fruits[i].level > m) m = fruits[i].level;
  return m;
}

static void execCommand(const char *line) {
  char cmd[16] = {0};
  int a = 0, b = 0, c = 0;
  int n = sscanf(line, "%15s %d %d %d", cmd, &a, &b, &c);

  if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) { printHelp(); return; }

  if (!strcmp(cmd, "px") && n >= 3) {
    Serial.printf("[px] %d,%d = 0x%04X\n", a, b, M5.Display.readPixel(a, b));
    return;
  }

  if (!strcmp(cmd, "raw") && n >= 3) {
    uint16_t *cbuf = (uint16_t*)canvas.getBuffer();
    int sx = constrain(a,0,W-1), sy = constrain(b,0,H-1);
    Serial.printf("[raw] canvas=0x%04X px=0x%04X depth=%d\n", cbuf[sy*W+sx], (uint16_t)M5.Display.readPixel(sx,sy), (int)canvas.getColorDepth());
    return;
  }

  if (!strcmp(cmd, "shot") && n >= 4) {
    // 从 canvas 离屏缓冲读取区域，输出 P6 PPM（二进制 RGB888），用于上位机截图分析
    int shArg = 0;
    sscanf(line, "%15s %d %d %d %d", cmd, &a, &b, &c, &shArg);
    int sx = constrain(a, 0, W-1), sy = constrain(b, 0, H-1);
    int sw = constrain(c, 1, W-sx), sh = constrain(shArg, 1, H-sy);
    uint16_t *cbuf = (uint16_t*)canvas.getBuffer();
    Serial.printf("P6\n%d %d\n255\n", sw, sh);
    for (int yy = sy; yy < sy+sh; ++yy) {
      for (int xx = sx; xx < sx+sw; ++xx) {
        uint16_t px = cbuf[yy*W + xx];
        uint16_t px16 = (uint16_t)((px << 8) | (px >> 8));  // canvas 内存为小端，需交换字节还原 RGB565
        uint8_t rgb[3] = { (uint8_t)(((px16>>11)&31)*8), (uint8_t)(((px16>>5)&63)*4), (uint8_t)((px16&31)*8) };
        Serial.write(rgb, 3);
      }
    }
    return;
  }

  if (!strcmp(cmd, "finfo")) {
    int shown = 0;
    for (int i = 0; i < MAX_FRUITS && shown < 8; ++i) {
      if (!fruits[i].alive) continue;
      Serial.printf("[finfo] %d lv=%d r=%.0f vx=%.1f vy=%.1f omega=%.2f angle=%.2f\n",
                    i, fruits[i].level, fruits[i].r, fruits[i].vx, fruits[i].vy,
                    fruits[i].omega, fruits[i].angle);
      ++shown;
    }
    if (!shown) Serial.println("[finfo] no fruits");
    return;
  }

  if (!strcmp(cmd, "info")) {
    Serial.printf("[info] state=%d score=%d best=%d fruits=%d next=%d aim=%.0f maxLv=%d over=%lums sound=%d cost=%.1fms\n",
                  (int)state, score, best, aliveCount(), nextLevel, aimX, maxLevel(),
                  (unsigned long)overMs, soundOn ? 1 : 0, loopCostX10 / 10.0f);
    Serial.printf("[perf] phys=%.1f back=%.1f draw=%.1f\n",
                  physCostX10 / 10.0f, bgCostX10 / 10.0f, drawCostX10 / 10.0f);
    return;
  }

  if (!strcmp(cmd, "new")) { resetGame(false); Serial.println("[new] game started"); return; }
  if (!strcmp(cmd, "reset")) { resetBest(); Serial.println("[reset] best cleared"); return; }

  if (!strcmp(cmd, "drop") && n >= 2) {
    bool ok = dropFruit((float)a, true);
    Serial.printf("[drop] x=%d ok=%d next=%d fruits=%d\n", a, ok ? 1 : 0, nextLevel, aliveCount());
    return;
  }

  if (!strcmp(cmd, "spawn") && n >= 4) {
    int idx = spawnFruit(a, (float)b, (float)c);
    Serial.printf("[spawn] lv=%d x=%d y=%d idx=%d\n", a, b, c, idx);
    return;
  }

  if (!strcmp(cmd, "step") && n >= 2) {
    int frames = constrain(a, 1, 3600);
    for (int i = 0; i < frames; ++i) {
      physicsStep(1.0f / 60.0f);
      updateEffects();
    }
    Serial.printf("[step] frames=%d score=%d fruits=%d maxLv=%d state=%d over=%lums\n",
                  frames, score, aliveCount(), maxLevel(), (int)state, (unsigned long)overMs);
    return;
  }

  if (!strcmp(cmd, "test")) {
    // 确定性自测：两个同级水果应合成一次，分数应增加，最大级别 >=1
    resetGame(false);
    int i0 = spawnFruit(0, 240.0f, 400.0f);
    int i1 = spawnFruit(0, 250.0f, 400.0f);
    for (int i = 0; i < 240; ++i) physicsStep(1.0f / 60.0f);
    bool pass = (i0 >= 0 && i1 >= 0 && score > 0 && maxLevel() >= 1);
    Serial.printf("[test] %s | score=%d maxLv=%d fruits=%d state=%d\n",
                  pass ? "PASS" : "FAIL", score, maxLevel(), aliveCount(), (int)state);
    resetGame(true);
    return;
  }

  if (!strcmp(cmd, "overtest")) {
    // 确定性自测：越线水果 + 已满足计时，应进入 Over 状态
    resetGame(false);
    int idx = spawnFruit(MAX_LEVEL, 240.0f, 150.0f);
    if (idx >= 0) fruits[idx].age = 2000;
    overMs = 1400;
    physicsStep(1.0f / 60.0f);
    bool pass = (state == SuikaState::Over);
    Serial.printf("[overtest] %s | state=%d over=%lums\n",
                  pass ? "PASS" : "FAIL", (int)state, (unsigned long)overMs);
    resetGame(true);
    return;
  }

  if (!strcmp(cmd, "sound") && n >= 2) {
    soundOn = a != 0;
    if (!soundOn) M5.Speaker.stop(CH_FX);
    Serial.printf("[sound] %d\n", soundOn ? 1 : 0);
    return;
  }
  if (!strcmp(cmd, "vol") && n >= 2) {
    int v = constrain(a, 0, 255);
    M5.Speaker.setVolume(v);
    Serial.printf("[vol] %d (gain %.0f%%)\n", v, 100.0f * v * v / (255.0f * 255.0f));
    return;
  }
  if (!strcmp(cmd, "tone") && n >= 2) {
    sfxTone(a, 600);
    Serial.printf("[tone] %d Hz 600ms\n", a);
    return;
  }

  Serial.printf("[cmd] unknown: %s\n", cmd);
}

static void handleSerial() {
  static char line[80];
  static int len = 0;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      line[len] = 0;
      if (len) execCommand(line);
      len = 0;
    } else if (len < (int)sizeof(line) - 1) line[len++] = c;
  }
}

// ---------------- 主程序 ----------------
void setup() {
  auto cfg = M5.config();
  cfg.serial_baudrate = 115200;
  cfg.fallback_board = m5gfx::board_t::board_M5CoreP4X;
  M5.begin(cfg);
  M5.Display.setBrightness(175);

  C_BG_TOP   = M5.Display.color565(7, 11, 28);
  C_BG_BOT   = M5.Display.color565(18, 27, 56);
  C_PANEL    = M5.Display.color565(10, 18, 38);
  C_FIELD    = M5.Display.color565(13, 23, 45);
  C_GRID     = M5.Display.color565(30, 54, 86);
  C_BORDER   = M5.Display.color565(38, 150, 190);
  C_CYAN     = M5.Display.color565(70, 226, 255);
  C_AMBER    = M5.Display.color565(255, 196, 90);
  C_TEXT     = M5.Display.color565(226, 238, 255);
  C_DIM      = M5.Display.color565(112, 136, 176);
  C_WHITE    = M5.Display.color565(255, 255, 255);
  C_FACE     = M5.Display.color565(28, 26, 42);
  C_STEM     = M5.Display.color565(120, 200, 110);
  C_LINE     = M5.Display.color565(60, 100, 140);

  FC[0]  = {M5.Display.color565(235, 70, 90),  M5.Display.color565(120, 25, 40),  M5.Display.color565(255, 170, 180), M5.Display.color565(110, 210, 110)};
  FC[1]  = {M5.Display.color565(255, 100, 120), M5.Display.color565(140, 35, 55), M5.Display.color565(255, 190, 195), M5.Display.color565(110, 210, 110)};
  FC[2]  = {M5.Display.color565(175, 100, 225), M5.Display.color565(80, 35, 130), M5.Display.color565(220, 180, 255), M5.Display.color565(110, 210, 110)};
  FC[3]  = {M5.Display.color565(255, 175, 65),  M5.Display.color565(150, 90, 20),  M5.Display.color565(255, 225, 150), M5.Display.color565(120, 205, 100)};
  FC[4]  = {M5.Display.color565(255, 145, 55),  M5.Display.color565(150, 70, 15),  M5.Display.color565(255, 215, 140), M5.Display.color565(120, 205, 100)};
  FC[5]  = {M5.Display.color565(255, 80, 80),   M5.Display.color565(135, 25, 30),  M5.Display.color565(255, 175, 165), M5.Display.color565(100, 195, 95)};
  FC[6]  = {M5.Display.color565(190, 220, 90),  M5.Display.color565(90, 120, 35),  M5.Display.color565(235, 250, 160), M5.Display.color565(110, 205, 110)};
  FC[7]  = {M5.Display.color565(255, 165, 155), M5.Display.color565(150, 70, 75),  M5.Display.color565(255, 220, 205), M5.Display.color565(110, 205, 110)};
  FC[8]  = {M5.Display.color565(255, 210, 70),  M5.Display.color565(150, 115, 20), M5.Display.color565(255, 245, 170), M5.Display.color565(100, 200, 100)};
  FC[9]  = {M5.Display.color565(140, 220, 125), M5.Display.color565(55, 125, 60),  M5.Display.color565(210, 255, 190), M5.Display.color565(100, 200, 100)};
  FC[10] = {M5.Display.color565(55, 190, 95),   M5.Display.color565(20, 105, 55),  M5.Display.color565(150, 245, 165), M5.Display.color565(90, 195, 90)};

  bootAt = millis();
  rngState = 0x9E3779B9u ^ (uint32_t)millis();
  canvas.setPsram(true);
  canvas.createSprite(W, H);
  loadBest();
  resetGame(true);

  M5.Speaker.setVolume(200);   // M5Unified 音量平方关系，200 ≈ 62% 增益
  M5.Speaker.stop();

  Serial.printf("[suika] ready | %dx%d | levels=%d\n", W, H, MAX_LEVEL + 1);
  printHelp();
}

void loop() {
  uint32_t now = millis();
  handleSerial();
  handleTouch();

  uint32_t p0 = millis();
  if (state == SuikaState::Playing) {
    // 60fps 下两个 120Hz 子步，堆叠更稳
    physicsStep(1.0f / 120.0f);
    physicsStep(1.0f / 120.0f);
    updateEffects();
  }
  uint16_t px = (uint16_t)((millis() - p0) * 10);
  physCostX10 = physCostX10 ? (uint16_t)((physCostX10 * 9 + px) / 10) : px;

  updateAudio(now);
  render(now);

  uint16_t costX10 = (uint16_t)((millis() - now) * 10);
  loopCostX10 = loopCostX10 ? (uint16_t)((loopCostX10 * 9 + costX10) / 10) : costX10;
  uint32_t elapsed = millis() - now;
  if (elapsed < FRAME_MS) delay(FRAME_MS - elapsed);
}
