/**
 * App_InfluxClient.cpp
 * climate_model.h over InfluxDB: live values, daily low/high and cached chart series.
 **/

#include "App_InfluxClient.h"

#include <Arduino.h>
#include <atomic>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>

#include "AppDefaults.h"
#include "AppSchema.h"
#include "App_Config.h"
#include "App_DataTask.h"
#include "App_Derived.h"
#include "App_Net.h"
#include "App_OpenMeteoClient.h"
#include "InfluxClient.h"
#include "climate_model.h"
#include "platform_hooks.h"

static const char *TAG = "influx";

#define SRC_MAX 24     // distinct (node, field) pairs the schema reads
#define NODE_MAX 4     // sensor nodes
#define REQ_MAX 16     // chart requests waiting for the cache (the GUI has 16 slots)
#define SCRATCH_MAX 3072 // chart points of one query (7D, 8 fields, both periods: 2696)
#define FLUX_MAX 2048

// ---------------------------------------------------------------- schema, resolved at init
struct Src
{
  uint8_t node;      // index into SCHEMA_NODES
  const char *field; // as stored
};
struct Met
{
  bool on; // has a schema row ("installed")
  schema_kind_t kind;
  int8_t a, b; // input sources (b: SCHEMA_HEAT_INDEX's humidity, else -1)
  float scale;
  uint8_t node;
};
static Src s_src[SRC_MAX];
static int s_nsrc;
static int s_nnode;
static uint32_t s_nodeMask[NODE_MAX]; // sources of each node (bit = source index)
static Met s_met[M_COUNT];

// ---------------------------------------------------------------- state (s_lock unless noted)
static SemaphoreHandle_t s_lock;
static InfluxClient s_db;     // data task only
static App_InfluxCfg s_cfg;   // data task: the settings s_db was set up with
static uint32_t s_cfgGen;     // data task: App_Config_InfluxGen() of s_cfg

struct Raw
{
  float v; // as stored (unscaled), NAN = none
  time_t t;
};
static Raw s_raw[SRC_MAX]; // latest value of each source
static time_t s_liveOk;    // last successful live poll

static float s_dayLo[SRC_MAX], s_dayHi[SRC_MAX]; // since local midnight s_dayMid (unscaled)
static time_t s_dayMid;                          // 0 = none yet

// Chart cache. A slot holds N = 2 * n + 1 windows of one source and range, oldest first:
// [0, n) the previous period, [n, 2n) the current one, [2n] the open window (now). Window i
// ends at e - (2n - 1 - i) * step, e being the job's aligned end (the last closed window).
struct Slot
{
  bool valid;
  float *y, *lo, *hi; // mean; daily min / max (RANGE_30D only, else null)
};
static Slot s_slot[SRC_MAX][RANGE_COUNT];

// One job per node and range keeps that node's slots current. e and due: data task writes
// (e under s_lock), getters read e under s_lock.
struct Job
{
  time_t e;      // aligned end of the cache's last closed window, 0 = none
  time_t due;    // next refresh; 0 = now
  esp_err_t err; // last result (a request waiting on a failed job is answered with it)
};
static Job s_job[NODE_MAX][RANGE_COUNT];

static time_t s_liveDue, s_statsDue; // data task
static bool s_backfillAll;           // data task: pull-to-refresh, retry every gap
static bool s_warmLogged;            // data task
static uint32_t s_warmQueries;       // data task

// Status for Settings > Database.
static struct
{
  bool connected;
  uint32_t latencyMs;
  time_t lastOk;
  uint32_t qOk, qFail;
  char lastError[96];
} s_st;

// Chart requests waiting for the cache (s_reqMux).
struct Req
{
  bool used;
  metric_id_t m;
  range_t r;
  uint8_t p;
  series_cb_t cb;
  void *user;
};
static Req s_req[REQ_MAX];
static portMUX_TYPE s_reqMux = portMUX_INITIALIZER_UNLOCKED;

// Query scratch (data task): parsed rows, committed to the cache under s_lock once complete.
struct Pt
{
  uint8_t src;
  uint8_t agg; // 0 mean, 1 min, 2 max
  uint16_t idx;
  float v;
};
static Pt *s_pts;
// Set last by App_InfluxClient_Init(): GUI hooks may run before the tables above are filled.
static std::atomic<bool> s_ready{false};
static char s_flux[FLUX_MAX];

// ---------------------------------------------------------------- small helpers
static uint16_t range_n(range_t r) { return (uint16_t)(range_span_s(r) / range_step_s(r)); }
static uint16_t slot_len(range_t r) { return (uint16_t)(2 * range_n(r) + 1); }

static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}

// Seconds the local clock is ahead of UTC at t (TZ as set by the platform).
static long utc_offset(time_t t)
{
  struct tm l;
  localtime_r(&t, &l);
  const int64_t asUtc = days_from_civil(l.tm_year + 1900, l.tm_mon + 1, l.tm_mday) * 86400 + l.tm_hour * 3600 +
                        l.tm_min * 60 + l.tm_sec;
  return (long)(asUtc - (int64_t)t);
}

// Window grid aligned to local multiples of step (local midnight for days). The same offset is
// passed to aggregateWindow so device and server agree.
static uint32_t grid_offset(uint32_t step, long utcOff)
{
  return (uint32_t)((((int64_t)-utcOff) % step + step) % step);
}
static time_t align_floor(time_t t, uint32_t step, uint32_t off)
{
  return t - (time_t)((((int64_t)t - off) % step + step) % step);
}

static void rfc3339(time_t t, char *out, size_t n)
{
  struct tm g;
  gmtime_r(&t, &g);
  strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &g);
}

static int node_index(const char *name)
{
  for (int i = 0; i < s_nnode; i++)
  {
    if (!strcmp(SCHEMA_NODES[i].node, name))
    {
      return i;
    }
  }
  return -1;
}

static int src_find(int node, const char *field)
{
  for (int i = 0; i < s_nsrc; i++)
  {
    if (s_src[i].node == node && !strcmp(s_src[i].field, field))
    {
      return i;
    }
  }
  return -1;
}

static int src_add(int node, const char *field)
{
  int i = src_find(node, field);
  if (i >= 0 || s_nsrc >= SRC_MAX)
  {
    return i;
  }
  s_src[s_nsrc] = {(uint8_t)node, field};
  s_nodeMask[node] |= 1u << s_nsrc;
  return s_nsrc++;
}

// Windows a late report can still change: the open one, the last closed one, plus two report
// periods' worth.
static int trailing_windows(int node, uint32_t step)
{
  return 2 + (int)((2u * SCHEMA_NODES[node].period_s + step - 1) / step);
}
// Interior gaps up to two report periods are bridged on the chart (slow node, not an outage).
static int bridge_run(int node, uint32_t step)
{
  return (int)(2u * SCHEMA_NODES[node].period_s / step);
}

// ---------------------------------------------------------------- metric values
static float derive(const Met &d, float a, float b, float elevation)
{
  a = isfinite(a) ? a * d.scale : NAN;
  b = isfinite(b) ? b * d.scale : NAN;
  switch (d.kind)
  {
  case SCHEMA_RAW:
    return a;
  case SCHEMA_AQI_FROM_PM25:
    return App_Derived_AqiFromPm25(a);
  case SCHEMA_HEAT_INDEX:
    return App_Derived_HeatIndex(a, b);
  case SCHEMA_PRESSURE_MSL:
    return App_Derived_PressureMsl(a, elevation);
  }
  return NAN;
}

// Metric m at window idx of its range-r slots (s_lock held). which: 0 mean, 1 low, 2 high.
// Derived low/high use the inputs' extremes: exact for AQI and pressure; the heat index pairs
// the extreme temperature with the mean humidity.
static float slot_value(const Met &d, range_t r, int idx, int which, float elevation)
{
  const Slot &sa = s_slot[d.a][r];
  const float *ya = which == 1 && sa.lo ? sa.lo : which == 2 && sa.hi ? sa.hi : sa.y;
  const float b = d.b >= 0 ? s_slot[d.b][r].y[idx] : NAN;
  return derive(d, ya[idx], b, elevation);
}

static bool slots_valid(const Met &d, range_t r)
{
  return s_slot[d.a][r].valid && (d.b < 0 || s_slot[d.b][r].valid);
}

static float live_value(const Met &d, time_t *t, float elevation)
{
  const Raw &ra = s_raw[d.a];
  const Raw rb = d.b >= 0 ? s_raw[d.b] : Raw{NAN, ra.t};
  const float v = derive(d, ra.v, rb.v, elevation);
  *t = isfinite(v) ? (ra.t < rb.t ? ra.t : rb.t) : 0;
  return v;
}

// ---------------------------------------------------------------- status
static void note_result(const InfluxResult &r)
{
  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (r.ok())
  {
    s_st.connected = true;
    s_st.latencyMs = r.latencyMs;
    s_st.lastOk = time(nullptr);
    s_st.qOk++;
    s_st.lastError[0] = '\0';
  }
  else
  {
    const bool first = s_st.connected || !s_st.lastError[0];
    s_st.connected = false;
    s_st.qFail++;
    if (r.err == InfluxErr::Network)
    {
      snprintf(s_st.lastError, sizeof(s_st.lastError), "No answer: %s", r.msg[0] ? r.msg : "network error");
    }
    else
    {
      snprintf(s_st.lastError, sizeof(s_st.lastError), "%s", r.msg[0] ? r.msg : influxErrName(r.err));
    }
    if (first)
    {
      ESP_LOGW(TAG, "query failed: %s", s_st.lastError);
    }
  }
  xSemaphoreGive(s_lock);
}

static void set_error(const char *msg)
{
  xSemaphoreTake(s_lock, portMAX_DELAY);
  s_st.connected = false;
  snprintf(s_st.lastError, sizeof(s_st.lastError), "%s", msg);
  xSemaphoreGive(s_lock);
}

static esp_err_t to_esp(const InfluxResult &r)
{
  switch (r.err)
  {
  case InfluxErr::None:
    return ESP_OK;
  case InfluxErr::Network:
    return ESP_ERR_TIMEOUT;
  case InfluxErr::Auth:
  case InfluxErr::NotConfigured:
    return ESP_ERR_INVALID_STATE;
  default:
    return ESP_FAIL;
  }
}

// Runs one query, updating the status and the busy spinner.
static InfluxResult run_query(FluxRowFn fn, void *ctx)
{
  App_DataTask_BusyBegin();
  const InfluxResult r = s_db.query(s_flux, fn, ctx);
  App_DataTask_BusyEnd();
  note_result(r);
  return r;
}

// ---------------------------------------------------------------- Flux text
struct Flux
{
  size_t len = 0;
  bool over = false;
  void f(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(s_flux + len, FLUX_MAX - len, fmt, ap);
    va_end(ap);
    if (k < 0 || len + (size_t)k >= FLUX_MAX)
    {
      over = true;
      len = FLUX_MAX - 1;
    }
    else
    {
      len += (size_t)k;
    }
  }
  // (r.loc == "indoor" and (r._field == "t" or ...)) for the sources in mask
  void node(int n, uint32_t mask)
  {
    f("(r.%s == \"%s\" and (", SCHEMA_NODE_TAG, SCHEMA_NODES[n].node);
    bool first = true;
    for (int i = 0; i < s_nsrc; i++)
    {
      if (mask & (1u << i) && s_src[i].node == n)
      {
        f("%sr._field == \"%s\"", first ? "" : " or ", s_src[i].field);
        first = false;
      }
    }
    f("))");
  }
  // from(...) |> range(start: <start>) |> filter(the sources in mask, any node)
  void from(const char *start, uint32_t mask)
  {
    f("from(bucket: \"%s\") |> range(start: %s) |> filter(fn: (r) => r._measurement == \"%s\" and (",
      s_cfg.bucket, start, SCHEMA_MEASUREMENT);
    bool first = true;
    for (int n = 0; n < s_nnode; n++)
    {
      if (mask & s_nodeMask[n])
      {
        f("%s", first ? "" : " or ");
        node(n, mask & s_nodeMask[n]);
        first = false;
      }
    }
    f("))");
  }
};

// Row callbacks: the column indices, looked up once per CSV block.
struct Cols
{
  uint32_t header = UINT32_MAX;
  int time = -1, value = -1, field = -1, node = -1, agg = -1;
  void update(const FluxRow &row)
  {
    if (row.headerId() == header)
    {
      return;
    }
    header = row.headerId();
    time = row.index("_time");
    value = row.index("_value");
    field = row.index("_field");
    node = row.index(SCHEMA_NODE_TAG);
    agg = row.index("a");
  }
  int src(const FluxRow &row, int fixedNode) const
  {
    const char *f = field >= 0 ? row.at(field) : nullptr;
    const int n = fixedNode >= 0 ? fixedNode : node >= 0 ? node_index(row.at(node)) : -1;
    return f && n >= 0 ? src_find(n, f) : -1;
  }
  float val(const FluxRow &row) const
  {
    float v;
    return value >= 0 && row.getFloat(value, &v) ? v : NAN;
  }
  uint8_t aggOf(const FluxRow &row) const
  {
    const char *a = agg >= 0 ? row.at(agg) : "";
    return !strcmp(a, "min") ? 1 : !strcmp(a, "max") ? 2 : 0;
  }
};

// ---------------------------------------------------------------- live
struct LiveCtx
{
  Cols c;
  Raw v[SRC_MAX];
};

static bool live_row(const FluxRow &row, void *user)
{
  LiveCtx &x = *(LiveCtx *)user;
  x.c.update(row);
  const int s = x.c.src(row, -1);
  time_t t;
  if (s >= 0 && x.c.time >= 0 && row.getTime(x.c.time, &t))
  {
    x.v[s] = {x.c.val(row), t};
  }
  return true;
}

static esp_err_t poll_live(time_t now)
{
  static LiveCtx x; // data task; ~300 B off the stack
  x.c = Cols();
  for (auto &r : x.v)
  {
    r = {NAN, 0};
  }
  Flux q;
  uint32_t all = 0;
  for (int n = 0; n < s_nnode; n++)
  {
    all |= s_nodeMask[n];
  }
  q.from(APP_INFLUX_LIVE_RANGE, all);
  q.f(" |> last() |> keep(columns: [\"_time\", \"_value\", \"_field\", \"%s\"])", SCHEMA_NODE_TAG);
  if (q.over)
  {
    return ESP_ERR_INVALID_SIZE;
  }
  const InfluxResult r = run_query(live_row, &x);
  if (!r.ok())
  {
    s_liveDue = now + APP_INFLUX_RETRY_S;
    return to_esp(r);
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  const bool first = !s_liveOk;
  memcpy(s_raw, x.v, sizeof(s_raw));
  s_liveOk = now;
  xSemaphoreGive(s_lock);
  // Aligned a few seconds past the poll grid so it coincides with the 1H chart refresh.
  s_liveDue = align_floor(now, APP_INFLUX_POLL_S, 0) + APP_INFLUX_POLL_S + 5;
  ESP_LOGD(TAG, "live: %u values, %u ms", (unsigned)r.rows, (unsigned)r.totalMs);
  if (first)
  {
    for (int n = 0; n < s_nnode; n++)
    {
      char line[200];
      size_t len = 0;
      for (int i = 0; i < s_nsrc && len < sizeof(line) - 24; i++)
      {
        if (s_src[i].node == n)
        {
          len += snprintf(line + len, sizeof(line) - len, "%s%s %.1f", len ? ", " : "", s_src[i].field, x.v[i].v);
        }
      }
      ESP_LOGI(TAG, "%s: %s", SCHEMA_NODES[n].node, line);
    }
  }
  return ESP_OK;
}

// ---------------------------------------------------------------- today's low / high
struct StatsCtx
{
  Cols c;
  float lo[SRC_MAX], hi[SRC_MAX];
};

static bool stats_row(const FluxRow &row, void *user)
{
  StatsCtx &x = *(StatsCtx *)user;
  x.c.update(row);
  const int s = x.c.src(row, -1);
  if (s >= 0)
  {
    (x.c.aggOf(row) == 2 ? x.hi : x.lo)[s] = x.c.val(row);
  }
  return true;
}

static esp_err_t poll_stats(time_t now)
{
  static StatsCtx x;
  x.c = Cols();
  for (int i = 0; i < SRC_MAX; i++)
  {
    x.lo[i] = x.hi[i] = NAN;
  }
  const time_t mid = align_floor(now, 86400, grid_offset(86400, utc_offset(now)));
  char start[24];
  rfc3339(mid, start, sizeof(start));
  uint32_t all = 0;
  for (int n = 0; n < s_nnode; n++)
  {
    all |= s_nodeMask[n];
  }
  Flux q;
  q.f("data = ");
  q.from(start, all);
  q.f(" |> toFloat()\nunion(tables: [data |> min() |> set(key: \"a\", value: \"min\"), "
      "data |> max() |> set(key: \"a\", value: \"max\")]) |> keep(columns: [\"_field\", \"_value\", \"%s\", \"a\"])",
      SCHEMA_NODE_TAG);
  if (q.over)
  {
    return ESP_ERR_INVALID_SIZE;
  }
  const InfluxResult r = run_query(stats_row, &x);
  if (!r.ok())
  {
    s_statsDue = now + APP_INFLUX_RETRY_S;
    return to_esp(r);
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  memcpy(s_dayLo, x.lo, sizeof(s_dayLo));
  memcpy(s_dayHi, x.hi, sizeof(s_dayHi));
  s_dayMid = mid;
  xSemaphoreGive(s_lock);
  s_statsDue = now + APP_INFLUX_STATS_S;
  return ESP_OK;
}

// ---------------------------------------------------------------- charts
struct SeriesCtx
{
  Cols c;
  int node;
  time_t base; // start of window 0
  uint32_t step;
  uint16_t len;
  uint32_t mask;
  uint32_t n; // points in s_pts
  bool full;  // more points than the scratch holds
};

static bool series_row(const FluxRow &row, void *user)
{
  SeriesCtx &x = *(SeriesCtx *)user;
  x.c.update(row);
  const int s = x.c.src(row, x.node);
  time_t t;
  if (s < 0 || !(x.mask & (1u << s)) || x.c.time < 0 || !row.getTime(x.c.time, &t) || t <= x.base)
  {
    return true;
  }
  // a window's row carries its end (the open one: the query's stop, "now")
  const int64_t idx = ((int64_t)(t - x.base) + x.step - 1) / x.step - 1;
  if (idx < 0 || idx >= x.len)
  {
    return true;
  }
  if (x.n >= SCRATCH_MAX)
  {
    x.full = true;
    return false;
  }
  s_pts[x.n++] = {(uint8_t)s, x.c.aggOf(row), (uint16_t)idx, x.c.val(row)};
  return true;
}

// Shifts a node's range-r slots to the grid ending at e, or drops them if the grid moved
// (time zone change) or nothing would remain. s_lock held.
static void shift_to(int node, range_t r, time_t e)
{
  Job &j = s_job[node][r];
  const uint32_t step = range_step_s(r);
  const uint16_t len = slot_len(r);
  const int64_t d = (int64_t)(e - j.e);
  const bool keep = j.e && d > 0 && d % step == 0 && d / step < len;
  const int k = keep ? (int)(d / step) : 0;
  for (int s = 0; s < s_nsrc; s++)
  {
    Slot &sl = s_slot[s][r];
    if (!(s_nodeMask[node] & (1u << s)) || !sl.valid)
    {
      continue;
    }
    if (!keep)
    {
      sl.valid = false;
      continue;
    }
    float *arr[3] = {sl.y, sl.lo, sl.hi};
    for (float *a : arr)
    {
      if (a)
      {
        memmove(a, a + k, sizeof(float) * (len - k));
        for (int i = len - k; i < len; i++)
        {
          a[i] = NAN;
        }
      }
    }
  }
  j.e = e;
}

// First window of a node's range-r slots to re-fetch: the trailing windows, plus any interior
// gap whose data resumed within APP_INFLUX_BACKFILL_S (any gap with s_backfillAll), since
// sensors upload a backlog after an outage. Leading and still-open gaps are skipped. s_lock held.
static int refetch_from(int node, range_t r, time_t now)
{
  const uint32_t step = range_step_s(r);
  const uint16_t len = slot_len(r);
  const time_t base = s_job[node][r].e - (time_t)(len - 1) * step;
  int from = len - trailing_windows(node, step);
  if (from < 0)
  {
    from = 0;
  }
  const int maxRun = bridge_run(node, step);
  for (int s = 0; s < s_nsrc; s++)
  {
    if (!(s_nodeMask[node] & (1u << s)))
    {
      continue;
    }
    const float *y = s_slot[s][r].y;
    bool seen = false;
    for (int i = 0; i < from; i++)
    {
      if (isfinite(y[i]))
      {
        seen = true;
        continue;
      }
      int k = i; // the gap is [i, k); k: where data resumed, len: it hasn't
      while (k < len && !isfinite(y[k]))
      {
        k++;
      }
      const time_t resumed = base + (time_t)(k + 1) * step; // end of the window data resumed in
      if (seen && k < len && k - i > maxRun && (s_backfillAll || now - resumed <= APP_INFLUX_BACKFILL_S))
      {
        from = i;
        break;
      }
      seen = seen || k < len;
      i = k;
    }
  }
  return from;
}

// One query for a node's range: a field not yet fully cached, else the stale windows of all
// its fields at once.
static esp_err_t run_job(int node, range_t r, time_t now)
{
  Job &j = s_job[node][r];
  const uint32_t step = range_step_s(r);
  const uint16_t len = slot_len(r);
  const time_t e = align_floor(now, step, grid_offset(step, utc_offset(now)));

  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (j.e != e)
  {
    shift_to(node, r, e);
  }
  int missing = -1;
  for (int s = 0; s < s_nsrc && missing < 0; s++)
  {
    if (s_nodeMask[node] & (1u << s) && !s_slot[s][r].valid)
    {
      missing = s;
    }
  }
  const uint32_t mask = missing >= 0 ? 1u << missing : s_nodeMask[node];
  const int from = missing >= 0 ? 0 : refetch_from(node, r, now);
  xSemaphoreGive(s_lock);

  static SeriesCtx x;
  x = SeriesCtx();
  x.node = node;
  x.base = e - (time_t)(len - 1) * step;
  x.step = step;
  x.len = len;
  x.mask = mask;

  char start[24];
  rfc3339(x.base + (time_t)from * step, start, sizeof(start));
  const uint32_t off = grid_offset(step, utc_offset(now));
  Flux q;
  q.f("import \"math\"\ndata = ");
  q.from(start, mask);
  q.f(" |> toFloat()\n");
  const char *round = "map(fn: (r) => ({r with _value: if exists r._value then math.round(x: r._value * 10.0) / 10.0 "
                      "else r._value}))";
  if (r == RANGE_30D)
  {
    q.f("union(tables: [");
    static const char *const fn[] = {"mean", "min", "max"};
    for (int a = 0; a < 3; a++)
    {
      q.f("%sdata |> aggregateWindow(every: %lus, offset: %lus, fn: %s, createEmpty: true) |> set(key: \"a\", "
          "value: \"%s\")",
          a ? ", " : "", (unsigned long)step, (unsigned long)off, fn[a], fn[a]);
    }
    q.f("]) |> %s |> keep(columns: [\"_time\", \"_value\", \"_field\", \"a\"])", round);
  }
  else
  {
    q.f("data |> aggregateWindow(every: %lus, offset: %lus, fn: mean, createEmpty: true) |> %s "
        "|> keep(columns: [\"_time\", \"_value\", \"_field\"])",
        (unsigned long)step, (unsigned long)off, round);
  }
  if (q.over)
  {
    j.err = ESP_ERR_INVALID_SIZE;
    j.due = now + APP_INFLUX_RETRY_S;
    return j.err;
  }

  const InfluxResult res = run_query(series_row, &x);
  if (!res.ok() || x.full)
  {
    if (x.full)
    {
      ESP_LOGW(TAG, "%s %s: more than %u points", SCHEMA_NODES[node].node, missing >= 0 ? s_src[missing].field : "*",
               SCRATCH_MAX);
    }
    j.err = res.ok() ? ESP_ERR_INVALID_SIZE : to_esp(res);
    j.due = now + APP_INFLUX_RETRY_S;
    return j.err;
  }
  s_warmQueries++;

  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (j.e == e) // the grid can't move meanwhile (data task only), but stay safe
  {
    for (int s = 0; s < s_nsrc; s++)
    {
      if (!(mask & (1u << s)))
      {
        continue;
      }
      Slot &sl = s_slot[s][r];
      for (int i = from; i < len; i++)
      {
        sl.y[i] = NAN;
        if (sl.lo)
        {
          sl.lo[i] = sl.hi[i] = NAN;
        }
      }
    }
    for (uint32_t k = 0; k < x.n; k++)
    {
      const Pt &p = s_pts[k];
      Slot &sl = s_slot[p.src][r];
      float *a = p.agg == 1 && sl.lo ? sl.lo : p.agg == 2 && sl.hi ? sl.hi : sl.y;
      a[p.idx] = p.v;
    }
    for (int s = 0; s < s_nsrc; s++)
    {
      if (mask & (1u << s))
      {
        s_slot[s][r].valid = true;
      }
    }
  }
  bool done = true;
  for (int s = 0; s < s_nsrc; s++)
  {
    if (s_nodeMask[node] & (1u << s) && !s_slot[s][r].valid)
    {
      done = false;
    }
  }
  xSemaphoreGive(s_lock);

  j.err = ESP_OK;
  if (done)
  {
    // the next window closes at e + step; a few seconds later its last report is in
    time_t next = e + (time_t)step + 5;
    if (next > now + APP_INFLUX_CHART_MAX_S)
    {
      next = now + APP_INFLUX_CHART_MAX_S;
    }
    j.due = next;
  }
  ESP_LOGD(TAG, "%s %u s x %u: %s from %d, %u rows, %u ms", SCHEMA_NODES[node].node, (unsigned)step, (unsigned)len,
           missing >= 0 ? s_src[missing].field : "all", from, (unsigned)res.rows, (unsigned)res.totalMs);
  return ESP_OK;
}

// ---------------------------------------------------------------- series out of the cache
static series_t *series_alloc(uint16_t n, bool minmax)
{
  series_t *s = (series_t *)heap_caps_calloc(1, sizeof(series_t), MALLOC_CAP_SPIRAM);
  if (!s)
  {
    return nullptr;
  }
  s->y = (float *)heap_caps_malloc(sizeof(float) * n, MALLOC_CAP_SPIRAM);
  if (minmax)
  {
    s->y_min = (float *)heap_caps_malloc(sizeof(float) * n, MALLOC_CAP_SPIRAM);
    s->y_max = (float *)heap_caps_malloc(sizeof(float) * n, MALLOC_CAP_SPIRAM);
  }
  if (!s->y || (minmax && (!s->y_min || !s->y_max)))
  {
    series_free(s);
    return nullptr;
  }
  s->n = n;
  return s;
}

// The series for (m, r, p) from the cache; nullptr if not cached or out of memory. s_lock held.
static series_t *build_series(metric_id_t m, range_t r, uint8_t p, esp_err_t *err)
{
  const Met &d = s_met[m];
  if (!slots_valid(d, r))
  {
    *err = ESP_ERR_NOT_FOUND;
    return nullptr;
  }
  const uint16_t n = range_n(r);
  const uint32_t step = range_step_s(r);
  const time_t e = s_job[d.node][r].e;
  const float elev = App_OpenMeteoClient_Elevation();
  const bool daily = r == RANGE_30D;
  series_t *s = series_alloc(daily ? n : n + 1, daily);
  if (!s)
  {
    *err = ESP_ERR_NO_MEM;
    return nullptr;
  }
  s->metric = m;
  s->range = r;
  s->periods_back = p;
  s->step_s = step;
  s->last_is_live = true;
  if (daily)
  {
    // today (the open window) last: days n + 1 .. 2n, or 1 .. n a period back
    const int first = p ? 1 : n + 1;
    for (int i = 0; i < n; i++)
    {
      s->y[i] = slot_value(d, r, first + i, 0, elev);
      s->y_min[i] = slot_value(d, r, first + i, 1, elev);
      s->y_max[i] = slot_value(d, r, first + i, 2, elev);
    }
    s->t0 = e - (time_t)(n - 1) * step + step / 2 - (time_t)p * range_span_s(r); // noon of the first day
  }
  else
  {
    // n closed windows, then the value at "now": the live one, or a period back the window
    // that held that moment
    const int first = p ? 0 : n;
    for (int i = 0; i < n; i++)
    {
      s->y[i] = slot_value(d, r, first + i, 0, elev);
    }
    App_Derived_Bridge(s->y, n, bridge_run(d.node, step));
    time_t t;
    s->y[n] = p ? slot_value(d, r, n, 0, elev) : live_value(d, &t, elev);
    s->t0 = e - (time_t)(n - 1) * step - (time_t)p * range_span_s(r);
  }
  *err = ESP_OK;
  return s;
}

// Answer the waiting chart requests that can be: cached now, or their job failed. Data task.
static void serve_requests(time_t now, bool failAll, esp_err_t failErr)
{
  for (int i = 0; i < REQ_MAX; i++)
  {
    portENTER_CRITICAL(&s_reqMux);
    const Req q = s_req[i];
    portEXIT_CRITICAL(&s_reqMux);
    if (!q.used)
    {
      continue;
    }
    const Job &j = s_job[s_met[q.m].node][q.r];
    esp_err_t err;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    series_t *s = build_series(q.m, q.r, q.p, &err);
    xSemaphoreGive(s_lock);
    if (!s && !failAll && !(j.err != ESP_OK && j.due > now) && err == ESP_ERR_NOT_FOUND)
    {
      continue; // still to fetch
    }
    if (!s)
    {
      err = failAll ? failErr : j.err != ESP_OK ? j.err : err;
    }
    portENTER_CRITICAL(&s_reqMux);
    s_req[i].used = false;
    portEXIT_CRITICAL(&s_reqMux);
    q.cb(s, s ? ESP_OK : err, q.user);
  }
}

// ---------------------------------------------------------------- scheduling
enum class Work : uint8_t
{
  None,
  Job,
  Live,
  Stats
};

static bool job_due(int node, range_t r, time_t now)
{
  const Job &j = s_job[node][r];
  return j.due <= now;
}

// Picks the next query: a requested chart, live values, chart warm-up, then today's low/high.
static Work pick(time_t now, int *node, range_t *range)
{
  for (int i = 0; i < REQ_MAX; i++)
  {
    portENTER_CRITICAL(&s_reqMux);
    const Req q = s_req[i];
    portEXIT_CRITICAL(&s_reqMux);
    if (q.used && job_due(s_met[q.m].node, q.r, now))
    {
      *node = s_met[q.m].node;
      *range = q.r;
      return Work::Job;
    }
  }
  if (s_liveDue <= now)
  {
    return Work::Live;
  }
  static const range_t order[] = {RANGE_24H, RANGE_6H, RANGE_1H, RANGE_7D, RANGE_30D};
  for (range_t r : order)
  {
    for (int n = 0; n < s_nnode; n++)
    {
      if (s_nodeMask[n] && job_due(n, r, now))
      {
        *node = n;
        *range = r;
        return Work::Job;
      }
    }
  }
  const time_t mid = align_floor(now, 86400, grid_offset(86400, utc_offset(now)));
  if (s_statsDue <= now || s_dayMid != mid)
  {
    return Work::Stats;
  }
  return Work::None;
}

// Clears all cached data (a different server or bucket was saved).
static void drop_cache(void)
{
  xSemaphoreTake(s_lock, portMAX_DELAY);
  for (auto &row : s_slot)
  {
    for (auto &sl : row)
    {
      sl.valid = false;
    }
  }
  for (int i = 0; i < SRC_MAX; i++)
  {
    s_raw[i] = {NAN, 0};
    s_dayLo[i] = s_dayHi[i] = NAN;
  }
  s_dayMid = 0;
  s_liveOk = 0;
  for (auto &row : s_job)
  {
    for (auto &j : row)
    {
      j = {0, 0, ESP_OK};
    }
  }
  memset(&s_st, 0, sizeof(s_st));
  xSemaphoreGive(s_lock);
  s_liveDue = s_statsDue = 0;
  s_warmLogged = false;
  s_warmQueries = 0;
}

// Configures s_db from the saved settings. The generation is read first, so a concurrent save
// is picked up on the next call.
static void connect_db(void)
{
  s_cfgGen = App_Config_InfluxGen();
  App_InfluxCfg c;
  App_Config_Influx(&c);
  const bool moved = strcmp(c.url, s_cfg.url) || strcmp(c.org, s_cfg.org) || strcmp(c.bucket, s_cfg.bucket);
  s_cfg = c;
  char token[128];
  if (!App_Config_InfluxToken(token, sizeof(token)))
  {
    token[0] = '\0';
  }
  InfluxConfig ic;
  ic.url = s_cfg.url;
  ic.org = s_cfg.org;
  ic.token = token;
  ic.timeoutMs = APP_HTTP_TIMEOUT_MS;
  const bool urlOk = s_db.begin(ic);
  memset(token, 0, sizeof(token));
  if (moved && s_pts)
  {
    drop_cache();
  }
  else
  {
    // same server, maybe a new token: retry what failed now
    for (auto &row : s_job)
    {
      for (auto &j : row)
      {
        if (j.err != ESP_OK)
        {
          j.due = 0;
        }
      }
    }
    s_liveDue = s_statsDue = 0;
  }
  if (!s_cfg.url[0])
  {
    set_error("No database set up yet");
  }
  else if (!urlOk)
  {
    set_error("Database address not usable (http:// only)");
    ESP_LOGE(TAG, "database URL not usable: %s", s_cfg.url);
  }
}

static bool ready(void)
{
  return s_db.configured() && App_Net_IsUp() && App_Net_TimeValid();
}

bool App_InfluxClient_HasWork(time_t now)
{
  int n;
  range_t r;
  return s_pts && ready() && pick(now, &n, &r) != Work::None;
}

esp_err_t App_InfluxClient_Service(time_t now, bool force)
{
  if (!s_pts)
  {
    return ESP_ERR_INVALID_STATE;
  }
  if (s_cfgGen != App_Config_InfluxGen())
  {
    ESP_LOGI(TAG, "database settings changed: reconnecting");
    connect_db();
  }
  if (force)
  {
    s_liveDue = s_statsDue = 0;
    for (auto &row : s_job)
    {
      for (auto &j : row)
      {
        j.due = 0;
      }
    }
    s_backfillAll = true;
  }
  if (!s_db.configured())
  {
    set_error(!s_cfg.url[0] || !s_cfg.org[0] ? "No database set up yet" : "No token yet: Settings > Database > Keys");
    serve_requests(now, true, ESP_ERR_INVALID_STATE);
    return force ? ESP_ERR_INVALID_STATE : ESP_OK;
  }
  if (!App_Net_IsUp() || !App_Net_TimeValid())
  {
    // nothing can be asked: the database counts as unreachable until a query answers again
    if (s_st.connected)
    {
      ESP_LOGW(TAG, "network down: the database is unreachable until it is back");
    }
    set_error(!App_Net_IsUp() ? (s_st.lastOk ? "No network" : "No network yet") : "Waiting for the clock");
    serve_requests(now, true, ESP_ERR_INVALID_STATE);
    return force ? ESP_ERR_INVALID_STATE : ESP_OK;
  }

  serve_requests(now, false, ESP_OK);
  int node = 0;
  range_t range = RANGE_1H;
  esp_err_t err = ESP_OK;
  switch (pick(now, &node, &range))
  {
  case Work::Live:
    err = poll_live(now);
    break;
  case Work::Stats:
    err = poll_stats(now);
    break;
  case Work::Job:
    err = run_job(node, range, now);
    break;
  case Work::None:
    s_backfillAll = false;
    if (!s_warmLogged && s_liveOk)
    {
      s_warmLogged = true;
      ESP_LOGI(TAG, "charts cached: %u queries, free internal %u B (min %u B)", (unsigned)s_warmQueries,
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
               (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    }
    break;
  }
  serve_requests(now, false, ESP_OK);
  return err;
}

// ---------------------------------------------------------------- init
esp_err_t App_InfluxClient_Init(void)
{
  if (s_pts)
  {
    return ESP_OK;
  }
  s_nnode = SCHEMA_NODE_COUNT < NODE_MAX ? (int)SCHEMA_NODE_COUNT : NODE_MAX;
  int metrics = 0;
  for (size_t i = 0; i < SCHEMA_METRIC_COUNT; i++)
  {
    const schema_metric_t &sm = SCHEMA_METRICS[i];
    const int node = node_index(sm.node);
    if (sm.metric >= M_COUNT || node < 0)
    {
      ESP_LOGE(TAG, "schema row %u: unknown metric or node '%s'", (unsigned)i, sm.node);
      continue;
    }
    const int a = src_add(node, sm.field);
    const int b = sm.field2 ? src_add(node, sm.field2) : -1;
    if (a < 0 || (sm.field2 && b < 0))
    {
      ESP_LOGE(TAG, "schema: more than %d fields", SRC_MAX);
      continue;
    }
    s_met[sm.metric] = {true, sm.kind, (int8_t)a, (int8_t)b, sm.scale, (uint8_t)node};
    metrics++;
  }

  size_t floats = 0;
  for (int r = 0; r < RANGE_COUNT; r++)
  {
    floats += (size_t)slot_len((range_t)r) * (r == RANGE_30D ? 3 : 1);
  }
  floats *= s_nsrc;
  float *pool = (float *)heap_caps_malloc(sizeof(float) * floats, MALLOC_CAP_SPIRAM);
  Pt *pts = (Pt *)heap_caps_malloc(sizeof(Pt) * SCRATCH_MAX, MALLOC_CAP_SPIRAM);
  s_lock = xSemaphoreCreateMutex();
  if (!pool || !pts || !s_lock)
  {
    ESP_LOGE(TAG, "out of memory");
    return ESP_ERR_NO_MEM;
  }
  for (int s = 0; s < s_nsrc; s++)
  {
    for (int r = 0; r < RANGE_COUNT; r++)
    {
      const uint16_t len = slot_len((range_t)r);
      Slot &sl = s_slot[s][r];
      sl.y = pool;
      pool += len;
      if (r == RANGE_30D)
      {
        sl.lo = pool;
        sl.hi = pool + len;
        pool += 2 * len;
      }
    }
  }
  for (int i = 0; i < SRC_MAX; i++)
  {
    s_raw[i] = {NAN, 0};
    s_dayLo[i] = s_dayHi[i] = NAN;
  }

  connect_db();
  s_pts = pts;
  s_ready = true;
  ESP_LOGI(TAG, "%d metrics from %d fields on %d nodes; chart cache %u KB PSRAM", metrics, s_nsrc, s_nnode,
           (unsigned)(floats * sizeof(float) / 1024));
  return ESP_OK;
}

// ---------------------------------------------------------------- climate_model.h
esp_err_t climate_get_live(live_snapshot_t *out)
{
  memset(out, 0, sizeof(*out));
  for (float &v : out->v)
  {
    v = NAN;
  }
  if (!s_ready)
  {
    return ESP_OK;
  }
  const float elev = App_OpenMeteoClient_Elevation();
  xSemaphoreTake(s_lock, portMAX_DELAY);
  for (int m = 0; m < M_COUNT; m++)
  {
    if (!s_met[m].on)
    {
      continue; // not installed: never reported
    }
    time_t t;
    out->v[m] = live_value(s_met[m], &t, elev);
    out->ok[m] = isfinite(out->v[m]);
    out->t[m] = t;
  }
  out->updated = s_liveOk;
  xSemaphoreGive(s_lock);
  return ESP_OK;
}

esp_err_t climate_get_stats(metric_id_t m, metric_stats_t *out)
{
  *out = {false, NAN, NAN, NAN, NAN, NAN};
  if (m >= M_COUNT || !s_ready || !s_met[m].on)
  {
    return ESP_ERR_NOT_FOUND;
  }
  const Met &d = s_met[m];
  const time_t now = time(nullptr);
  const time_t mid = align_floor(now, 86400, grid_offset(86400, utc_offset(now)));
  const float elev = App_OpenMeteoClient_Elevation();
  xSemaphoreTake(s_lock, portMAX_DELAY);

  float lo = NAN, hi = NAN;
  const bool day = s_dayMid == mid;
  const bool day24 = slots_valid(d, RANGE_24H);
  if (d.kind == SCHEMA_HEAT_INDEX)
  {
    // no input extreme gives the heat index's: today's 15-minute windows instead
    if (day24)
    {
      const time_t e = s_job[d.node][RANGE_24H].e;
      const uint32_t step = range_step_s(RANGE_24H);
      const uint16_t len = slot_len(RANGE_24H);
      for (int i = 0; i < len - 1; i++)
      {
        if (e - (time_t)(len - 2 - i) * step <= mid)
        {
          continue; // ended before midnight
        }
        const float v = slot_value(d, RANGE_24H, i, 0, elev);
        lo = fminf(lo, v); // fminf ignores NAN
        hi = fmaxf(hi, v);
      }
    }
  }
  else if (day)
  {
    lo = derive(d, s_dayLo[d.a], NAN, elev);
    hi = derive(d, s_dayHi[d.a], NAN, elev);
  }
  time_t t;
  const float live = live_value(d, &t, elev);
  if (t >= mid)
  {
    lo = fminf(lo, live);
    hi = fmaxf(hi, live);
  }
  out->today_min = lo;
  out->today_max = hi;

  if (day24)
  {
    // the window that held the moment 24 h / 3 h ago (a neighbour if that one is empty)
    const int last = slot_len(RANGE_24H) - 1; // the open window
    const uint32_t step = range_step_s(RANGE_24H);
    const int at[2] = {last - (int)(86400 / step), last - (int)(3 * 3600 / step)};
    float v[2];
    for (int k = 0; k < 2; k++)
    {
      v[k] = slot_value(d, RANGE_24H, at[k], 0, elev);
      for (int dd = 1; dd <= 1 && !isfinite(v[k]); dd++)
      {
        v[k] = slot_value(d, RANGE_24H, at[k] - dd, 0, elev);
        if (!isfinite(v[k]))
        {
          v[k] = slot_value(d, RANGE_24H, at[k] + dd, 0, elev);
        }
      }
    }
    out->ago_24h = v[0];
    out->ago_3h = v[1];
  }
  out->ok = day || day24 || isfinite(live);
  xSemaphoreGive(s_lock);
  return out->ok ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t climate_query_series(metric_id_t m, range_t r, uint8_t periods_back, series_cb_t cb, void *user)
{
  if (m >= M_COUNT || r >= RANGE_COUNT || !cb)
  {
    return ESP_ERR_INVALID_ARG;
  }
  if (!s_ready || !s_met[m].on)
  {
    return ESP_ERR_NOT_FOUND; // not installed (or not set up yet)
  }
  if (periods_back > 1)
  {
    return ESP_ERR_NOT_SUPPORTED; // the cache holds this period and the one before
  }
  esp_err_t err;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  series_t *s = build_series(m, r, periods_back, &err);
  xSemaphoreGive(s_lock);
  if (s)
  {
    cb(s, ESP_OK, user); // cached: at once, on the caller's task
    return ESP_OK;
  }
  if (err != ESP_ERR_NOT_FOUND)
  {
    return err;
  }
  if (!s_db.configured() || !App_Net_IsUp())
  {
    return ESP_ERR_INVALID_STATE;
  }
  portENTER_CRITICAL(&s_reqMux);
  int i = 0;
  while (i < REQ_MAX && s_req[i].used)
  {
    i++;
  }
  if (i < REQ_MAX)
  {
    s_req[i] = {true, m, r, periods_back, cb, user};
  }
  portEXIT_CRITICAL(&s_reqMux);
  if (i == REQ_MAX)
  {
    return ESP_ERR_NO_MEM;
  }
  App_DataTask_Wake();
  return ESP_OK;
}

void series_free(series_t *s)
{
  if (!s)
  {
    return;
  }
  free(s->y);
  free(s->y_min);
  free(s->y_max);
  free(s);
}

// Wind rose: no wind data in the schema, so always ESP_ERR_NOT_FOUND.
esp_err_t climate_get_wind_rose(range_t r, wind_rose_t *out)
{
  if (!out || r >= RANGE_COUNT)
  {
    return ESP_ERR_INVALID_ARG;
  }
  memset(out, 0, sizeof(*out));
  out->range = r;
  return ESP_ERR_NOT_FOUND;
}

void climate_get_db_status(db_status_t *out)
{
  memset(out, 0, sizeof(*out));
  App_InfluxCfg c;
  App_Config_Influx(&c);
  snprintf(out->url, sizeof(out->url), "%s", c.url);
  snprintf(out->org, sizeof(out->org), "%s", c.org);
  snprintf(out->bucket, sizeof(out->bucket), "%s", c.bucket);
  out->poll_s = APP_INFLUX_POLL_S;
  if (!s_ready)
  {
    return;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  out->connected = s_st.connected;
  out->latency_ms = s_st.latencyMs;
  out->last_ok = s_st.lastOk;
  out->q_ok = s_st.qOk;
  out->q_fail = s_st.qFail;
  snprintf(out->last_error, sizeof(out->last_error), "%s", s_st.lastError);
  xSemaphoreGive(s_lock);
}
