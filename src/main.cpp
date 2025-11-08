#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <SPIFFS.h>
#include <FS.h>
#include <ArduinoJson.h>
#include <vector>
#include <algorithm>
#include <time.h>
#include <sys/time.h>
#include <cmath>
#include <cstdint>
#include <esp_system.h>

namespace {
constexpr const char *kApSsid = "RoomTempHub";
constexpr const char *kApPassword = "esp32logger";
constexpr const char *kDataFile = "/measurements.log";
constexpr uint8_t kApMaxConnections = 8;
constexpr uint16_t kServerPort = 80;
constexpr uint32_t kRetentionDays = 7;  // can be changed to keep more/less history
constexpr time_t kSecondsPerDay = 24 * 60 * 60;
constexpr time_t kRetentionWindow = kRetentionDays * kSecondsPerDay;

// Simulation parameters.
constexpr bool kEnableSimulation = true;
constexpr double kSimulationTimeFactor = 10.0;       // 10x faster than real time
constexpr double kSimulationIntervalSeconds = 10.0;  // simulated interval between measurements

struct SimulatedRoom {
  String name;
  float temperature;
  float target_low;
  float target_high;
  double heating_tau;   // seconds
  double cooling_tau;   // seconds
  double phase_timer;   // seconds remaining in current phase
  double high_duration; // seconds for heating phase
  double low_duration;  // seconds for cooling phase
  float noise_sigma;
  bool heating;
};

struct Measurement {
  String room;
  time_t timestamp;
  float temperature;
};

std::vector<Measurement> measurements;
WebServer server(kServerPort);

std::vector<SimulatedRoom> simulated_rooms;
unsigned long last_simulation_millis = 0;
double simulation_elapsed_seconds = 0.0;
double simulation_measurement_accumulator = 0.0;
double simulation_base_epoch = 0.0;

String escapeJson(const String &value) {
  String escaped;
  escaped.reserve(value.length() + 4);
  for (size_t i = 0; i < value.length(); ++i) {
    char c = value.charAt(i);
    switch (c) {
      case '\\':
      case '"':
        escaped += '\\';
        escaped += c;
        break;
      case '\n':
        escaped += "\\n";
        break;
      case '\r':
        escaped += "\\r";
        break;
      case '\t':
        escaped += "\\t";
        break;
      default:
        escaped += c;
        break;
    }
  }
  return escaped;
}

String isoFromTimestamp(time_t ts) {
  if (ts <= 0) {
    return "";
  }
  struct tm timeinfo;
  gmtime_r(&ts, &timeinfo);
  char buffer[25];
  strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &timeinfo);
  return String(buffer);
}

float randomFloat(float min_value, float max_value) {
  uint32_t raw = esp_random();
  const float unit = static_cast<float>(raw) / static_cast<float>(UINT32_MAX);
  return min_value + (max_value - min_value) * unit;
}

time_t simulationNow() {
  if (!kEnableSimulation) {
    return time(nullptr);
  }
  double now_epoch = simulation_base_epoch + simulation_elapsed_seconds;
  if (now_epoch < 100000.0) {
    now_epoch = 1700000000.0 + simulation_elapsed_seconds;
  }
  return static_cast<time_t>(now_epoch);
}

void resetSimulationClock(time_t reference_epoch) {
  if (!kEnableSimulation) {
    return;
  }
  if (reference_epoch <= 100000) {
    reference_epoch = 1700000000;
  }
  simulation_base_epoch = static_cast<double>(reference_epoch) - simulation_elapsed_seconds;
}

float approachExponential(float current, float target, double tau_seconds, double dt_seconds) {
  if (tau_seconds <= 0.0) {
    return target;
  }
  const double alpha = 1.0 - std::exp(-dt_seconds / tau_seconds);
  return current + static_cast<float>((target - current) * alpha);
}

void prepareSimulatedRooms() {
  if (!kEnableSimulation) {
    return;
  }
  simulated_rooms.clear();
  const char *room_names[] = {"Obývák", "Ložnice", "Dětský pokoj", "Kuchyň", "Pracovna"};
  for (const char *name : room_names) {
    SimulatedRoom room;
    room.name = String(name);
    room.target_low = randomFloat(14.5f, 19.0f);
    room.target_high = randomFloat(20.5f, 26.5f);
    room.temperature = randomFloat(room.target_low, room.target_high);
    room.heating_tau = randomFloat(600.0f, 1200.0f);   // 10-20 minutes to heat up
    room.cooling_tau = randomFloat(1800.0f, 3600.0f);  // 30-60 minutes to cool down
    room.high_duration = randomFloat(1800.0f, 5400.0f);  // 30-90 minutes heating
    room.low_duration = randomFloat(2400.0f, 7200.0f);   // 40-120 minutes cooling
    room.phase_timer = room.low_duration;
    room.noise_sigma = 0.1f;
    room.heating = false;
    simulated_rooms.push_back(room);
  }
  last_simulation_millis = millis();
  simulation_elapsed_seconds = 0.0;
  simulation_measurement_accumulator = 0.0;
  time_t now_epoch = time(nullptr);
  if (now_epoch <= 100000) {
    now_epoch = 1700000000;
  }
  simulation_base_epoch = static_cast<double>(now_epoch);
}

void stepSimulation(double dt_seconds) {
  if (!kEnableSimulation || simulated_rooms.empty()) {
    return;
  }
  simulation_elapsed_seconds += dt_seconds;
  simulation_measurement_accumulator += dt_seconds;

  for (SimulatedRoom &room : simulated_rooms) {
    if (room.heating) {
      room.temperature = approachExponential(room.temperature, room.target_high, room.heating_tau, dt_seconds);
    } else {
      room.temperature = approachExponential(room.temperature, room.target_low, room.cooling_tau, dt_seconds);
    }

    // Gaussian noise approximation using central limit theorem
    float noise = 0.0f;
    for (int i = 0; i < 3; ++i) {
      noise += randomFloat(-1.0f, 1.0f);
    }
    noise *= room.noise_sigma * 0.5f;
    room.temperature += noise;

    room.temperature = std::max(12.0f, std::min(28.0f, room.temperature));

    room.phase_timer -= dt_seconds;
    if (room.phase_timer <= 0.0) {
      room.heating = !room.heating;
      if (room.heating) {
        room.target_high = randomFloat(22.0f, 27.5f);
        room.high_duration = randomFloat(1800.0f, 5400.0f);
        room.phase_timer = room.high_duration;
      } else {
        room.target_low = randomFloat(14.0f, 19.5f);
        room.low_duration = randomFloat(2400.0f, 7200.0f);
        room.phase_timer = room.low_duration;
      }
    }
  }

  while (simulation_measurement_accumulator >= kSimulationIntervalSeconds) {
    simulation_measurement_accumulator -= kSimulationIntervalSeconds;
    time_t ts = simulationNow();
    for (const SimulatedRoom &room : simulated_rooms) {
      Measurement m{room.name, ts, room.temperature};
      addMeasurement(m);
    }
  }
}

void updateSimulation() {
  if (!kEnableSimulation || simulated_rooms.empty()) {
    return;
  }
  unsigned long now_ms = millis();
  if (last_simulation_millis == 0) {
    last_simulation_millis = now_ms;
    return;
  }
  unsigned long delta_ms = now_ms - last_simulation_millis;
  last_simulation_millis = now_ms;
  double real_seconds = static_cast<double>(delta_ms) / 1000.0;
  if (real_seconds <= 0.0) {
    return;
  }
  double simulated_seconds = real_seconds * kSimulationTimeFactor;
  stepSimulation(simulated_seconds);
}

void saveAllMeasurements();
void pruneOldMeasurements(bool rewrite_file = true);
void addMeasurement(const Measurement &measurement);

void loadMeasurements() {
  measurements.clear();
  if (!SPIFFS.exists(kDataFile)) {
    return;
  }
  File file = SPIFFS.open(kDataFile, FILE_READ);
  if (!file) {
    Serial.println(F("Failed to open measurement file"));
    return;
  }
  while (file.available()) {
    String line = file.readStringUntil('\n');
    line.trim();
    if (line.isEmpty()) {
      continue;
    }
    int first_sep = line.indexOf('|');
    int second_sep = line.indexOf('|', first_sep + 1);
    if (first_sep < 0 || second_sep < 0) {
      continue;
    }
    String ts_str = line.substring(0, first_sep);
    String room = line.substring(first_sep + 1, second_sep);
    String temp_str = line.substring(second_sep + 1);

    time_t ts = static_cast<time_t>(strtoll(ts_str.c_str(), nullptr, 10));
    float temperature = temp_str.toFloat();
    measurements.push_back({room, ts, temperature});
  }
  file.close();
  std::sort(measurements.begin(), measurements.end(),
            [](const Measurement &a, const Measurement &b) { return a.timestamp < b.timestamp; });
  pruneOldMeasurements(false);
}

void saveAllMeasurements() {
  File file = SPIFFS.open(kDataFile, FILE_WRITE);
  if (!file) {
    Serial.println(F("Failed to write measurement file"));
    return;
  }
  for (const Measurement &m : measurements) {
    file.print(static_cast<long long>(m.timestamp));
    file.print('|');
    file.print(m.room);
    file.print('|');
    file.println(m.temperature, 4);
  }
  file.close();
}

void pruneOldMeasurements(bool rewrite_file) {
  time_t now = time(nullptr);
  if (now < 100000) {
    // Time not set – do not prune until the user synchronises.
    return;
  }
  const time_t threshold = now - kRetentionWindow;
  auto new_end = std::remove_if(measurements.begin(), measurements.end(),
                                [threshold](const Measurement &m) { return m.timestamp < threshold; });
  bool changed = new_end != measurements.end();
  if (changed) {
    measurements.erase(new_end, measurements.end());
    if (rewrite_file) {
      saveAllMeasurements();
    }
  }
}

void addMeasurement(const Measurement &measurement) {
  measurements.push_back(measurement);
  std::sort(measurements.begin(), measurements.end(),
            [](const Measurement &a, const Measurement &b) { return a.timestamp < b.timestamp; });
  pruneOldMeasurements(false);
  saveAllMeasurements();
}

String buildMeasurementsJson() {
  String json;
  json.reserve(measurements.size() * 80 + 2);
  json += '[';
  for (size_t i = 0; i < measurements.size(); ++i) {
    const Measurement &m = measurements[i];
    if (i > 0) {
      json += ',';
    }
    json += '{';
    json += "\"room\":\"";
    json += escapeJson(m.room);
    json += "\",\"timestamp\":";
    json += String(static_cast<long long>(m.timestamp));
    json += ",\"temperature\":";
    json += String(m.temperature, 2);
    json += '}';
  }
  json += ']';
  return json;
}

const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="cs">
<head>
  <meta charset="UTF-8" />
  <title>ESP32 Room Logger</title>
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <style>
    :root {
      color-scheme: light dark;
      font-family: system-ui, sans-serif;
      background: #111827;
      color: #f9fafb;
    }
    body {
      max-width: 960px;
      margin: 0 auto;
      padding: 16px;
    }
    h1 {
      font-size: 1.8rem;
      margin-bottom: 0.5rem;
    }
    section {
      margin-bottom: 2rem;
      background: rgba(255, 255, 255, 0.05);
      border-radius: 12px;
      padding: 16px;
      box-shadow: 0 4px 20px rgba(15, 23, 42, 0.3);
    }
    label {
      display: block;
      margin-bottom: 0.5rem;
      font-weight: 600;
    }
    input, button {
      width: 100%;
      padding: 0.6rem;
      border-radius: 8px;
      border: none;
      margin-bottom: 0.75rem;
      font-size: 1rem;
    }
    button {
      cursor: pointer;
      background: linear-gradient(135deg, #4f46e5, #06b6d4);
      color: #fff;
      font-weight: 600;
    }
    canvas {
      width: 100%;
      height: 320px;
      background: rgba(15, 23, 42, 0.7);
      border-radius: 12px;
      padding: 12px;
    }
    .room-grid {
      display: grid;
      gap: 16px;
      grid-template-columns: repeat(auto-fit, minmax(220px, 1fr));
    }
    .room-card {
      background: rgba(15, 23, 42, 0.7);
      border-radius: 12px;
      padding: 12px;
      box-shadow: inset 0 0 0 1px rgba(148, 163, 184, 0.1);
      display: flex;
      flex-direction: column;
      gap: 8px;
    }
    .room-card canvas {
      height: 180px;
    }
    .room-title {
      margin: 0;
      font-size: 1rem;
    }
    .room-summary {
      margin: 0;
      font-size: 0.85rem;
      color: rgba(226, 232, 240, 0.9);
    }
    table {
      width: 100%;
      border-collapse: collapse;
      margin-top: 1rem;
    }
    th, td {
      text-align: left;
      padding: 0.5rem;
      border-bottom: 1px solid rgba(148, 163, 184, 0.3);
      font-size: 0.9rem;
    }
    .legend {
      display: flex;
      flex-wrap: wrap;
      gap: 12px;
      margin-top: 0.75rem;
    }
    .legend-item {
      display: flex;
      align-items: center;
      gap: 6px;
      font-size: 0.85rem;
    }
    .legend-swatch {
      width: 14px;
      height: 14px;
      border-radius: 4px;
    }
    .status {
      font-size: 0.85rem;
      opacity: 0.8;
    }
    @media (max-width: 640px) {
      canvas {
        height: 240px;
      }
      .room-card canvas {
        height: 140px;
      }
      th, td {
        font-size: 0.8rem;
      }
    }
  </style>
</head>
<body>
  <h1>ESP32 Room Logger</h1>
  <section>
    <h2>Synchronizace času</h2>
    <p>Zadejte aktuální datum a čas (místní čas). ESP32 si čas uloží a použije pro časová razítka.</p>
    <form id="time-form">
      <label for="time-input">Aktuální čas</label>
      <input id="time-input" type="datetime-local" required />
      <button type="submit">Nastavit čas</button>
      <p class="status" id="time-status"></p>
    </form>
  </section>

  <section>
    <h2>Měření</h2>
    <canvas id="chart" width="900" height="360"></canvas>
    <div class="legend" id="legend"></div>
    <p class="status" id="data-status"></p>
    <table>
      <thead>
        <tr>
          <th>Místnost</th>
          <th>Teplota [°C]</th>
          <th>Čas</th>
        </tr>
      </thead>
      <tbody id="data-table"></tbody>
    </table>
  </section>

  <section>
    <h2>Grafy podle místnosti</h2>
    <div id="room-charts" class="room-grid"></div>
  </section>

  <section>
    <h2>API</h2>
    <p class="status">
      POST <code>/api/push</code> s JSON <code>{"room":"kuchyn","temperature":22.5,"timestamp":1700000000}</code>.<br />
      Volitelně lze timestamp vynechat a použije se aktuální čas ESP32.
    </p>
  </section>

  <script>
    const colors = [
      '#6366F1', '#EC4899', '#22C55E', '#F97316', '#14B8A6', '#8B5CF6', '#F59E0B', '#3B82F6', '#EF4444', '#0EA5E9'
    ];

    function groupByRoom(measurements) {
      const rooms = new Map();
      for (const item of measurements) {
        if (!rooms.has(item.room)) {
          rooms.set(item.room, []);
        }
        rooms.get(item.room).push(item);
      }
      for (const list of rooms.values()) {
        list.sort((a, b) => a.timestamp - b.timestamp);
      }
      return rooms;
    }

    function renderLegend(rooms) {
      const legend = document.getElementById('legend');
      legend.innerHTML = '';
      let index = 0;
      for (const [room] of rooms) {
        const item = document.createElement('div');
        item.className = 'legend-item';
        const swatch = document.createElement('div');
        swatch.className = 'legend-swatch';
        swatch.style.background = colors[index % colors.length];
        const label = document.createElement('span');
        label.textContent = room;
        item.appendChild(swatch);
        item.appendChild(label);
        legend.appendChild(item);
        index++;
      }
    }

    function formatTimestamp(ts) {
      const date = new Date(ts * 1000);
      return date.toLocaleString();
    }

    function renderTable(measurements) {
      const tbody = document.getElementById('data-table');
      tbody.innerHTML = '';
      const latestByRoom = new Map();
      for (const item of measurements) {
        const current = latestByRoom.get(item.room);
        if (!current || current.timestamp < item.timestamp) {
          latestByRoom.set(item.room, item);
        }
      }
      const sorted = [...latestByRoom.values()].sort((a, b) => a.room.localeCompare(b.room, 'cs'));
      for (const row of sorted) {
        const tr = document.createElement('tr');
        const roomTd = document.createElement('td');
        roomTd.textContent = row.room;
        const tempTd = document.createElement('td');
        tempTd.textContent = row.temperature.toFixed(2);
        const timeTd = document.createElement('td');
        timeTd.textContent = formatTimestamp(row.timestamp);
        tr.appendChild(roomTd);
        tr.appendChild(tempTd);
        tr.appendChild(timeTd);
        tbody.appendChild(tr);
      }
    }

    function drawSeries(ctx, points, color, padding) {
      if (!points.length) {
        return;
      }
      const width = ctx.canvas.width - padding * 2;
      const height = ctx.canvas.height - padding * 2;
      const minTime = Math.min(...points.map(p => p.timestamp));
      const maxTime = Math.max(...points.map(p => p.timestamp));
      const minTemp = Math.min(...points.map(p => p.temperature));
      const maxTemp = Math.max(...points.map(p => p.temperature));
      const xScale = (value) => {
        if (maxTime === minTime) {
          return padding + width / 2;
        }
        return padding + ((value - minTime) / (maxTime - minTime)) * width;
      };
      const yScale = (value) => {
        if (maxTemp === minTemp) {
          return padding + height / 2;
        }
        return padding + height - ((value - minTemp) / (maxTemp - minTemp)) * height;
      };

      ctx.strokeStyle = 'rgba(148, 163, 184, 0.35)';
      ctx.lineWidth = 1;
      ctx.strokeRect(padding, padding, width, height);

      ctx.strokeStyle = color;
      ctx.lineWidth = 2;
      ctx.beginPath();
      points.forEach((point, index) => {
        const x = xScale(point.timestamp);
        const y = yScale(point.temperature);
        if (index === 0) {
          ctx.moveTo(x, y);
        } else {
          ctx.lineTo(x, y);
        }
      });
      ctx.stroke();

      ctx.fillStyle = color;
      ctx.font = '10px system-ui';
      ctx.textAlign = 'right';
      ctx.fillText(points[points.length - 1].temperature.toFixed(1) + ' °C', padding + width, padding + 12);
    }

    function renderRoomCharts(rooms) {
      const container = document.getElementById('room-charts');
      container.innerHTML = '';
      if (!rooms.size) {
        const info = document.createElement('p');
        info.className = 'status';
        info.textContent = 'Pro jednotlivé místnosti zatím nejsou k dispozici žádné hodnoty.';
        container.appendChild(info);
        return;
      }
      let index = 0;
      for (const [room, points] of rooms) {
        const card = document.createElement('div');
        card.className = 'room-card';
        const title = document.createElement('h3');
        title.className = 'room-title';
        title.textContent = room;
        const summary = document.createElement('p');
        summary.className = 'room-summary';
        const latest = points[points.length - 1];
        summary.textContent = `Poslední hodnota: ${latest.temperature.toFixed(1)} °C (${formatTimestamp(latest.timestamp)})`;
        const canvas = document.createElement('canvas');
        canvas.width = 320;
        canvas.height = 180;
        card.appendChild(title);
        card.appendChild(summary);
        card.appendChild(canvas);
        container.appendChild(card);
        const ctx = canvas.getContext('2d');
        ctx.clearRect(0, 0, canvas.width, canvas.height);
        drawSeries(ctx, points, colors[index % colors.length], 24);
        index++;
      }
    }

    function renderChart(measurements) {
      const canvas = document.getElementById('chart');
      const ctx = canvas.getContext('2d');
      ctx.clearRect(0, 0, canvas.width, canvas.height);

      if (!measurements.length) {
        ctx.fillStyle = '#94A3B8';
        ctx.font = '18px system-ui';
        ctx.fillText('Žádná data zatím nejsou k dispozici.', 20, canvas.height / 2);
        renderLegend(new Map());
        renderRoomCharts(new Map());
        return;
      }

      const rooms = groupByRoom(measurements);
      const allPoints = measurements;
      const minTime = Math.min(...allPoints.map(p => p.timestamp));
      const maxTime = Math.max(...allPoints.map(p => p.timestamp));
      const minTemp = Math.min(...allPoints.map(p => p.temperature));
      const maxTemp = Math.max(...allPoints.map(p => p.temperature));
      const padding = 50;
      const width = canvas.width - padding * 2;
      const height = canvas.height - padding * 2;

      const xScale = (value) => {
        if (maxTime === minTime) {
          return padding + width / 2;
        }
        return padding + ((value - minTime) / (maxTime - minTime)) * width;
      };
      const yScale = (value) => {
        if (maxTemp === minTemp) {
          return padding + height / 2;
        }
        return padding + height - ((value - minTemp) / (maxTemp - minTemp)) * height;
      };

      ctx.strokeStyle = 'rgba(148, 163, 184, 0.5)';
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.moveTo(padding, padding);
      ctx.lineTo(padding, padding + height);
      ctx.lineTo(padding + width, padding + height);
      ctx.stroke();

      ctx.fillStyle = 'rgba(148, 163, 184, 0.6)';
      ctx.font = '12px system-ui';

      for (let i = 0; i <= 5; i++) {
        const t = minTime + (i / 5) * (maxTime - minTime);
        const x = xScale(t);
        ctx.beginPath();
        ctx.moveTo(x, padding + height);
        ctx.lineTo(x, padding + height + 6);
        ctx.stroke();
        const label = new Date(t * 1000).toLocaleTimeString();
        ctx.save();
        ctx.translate(x, padding + height + 18);
        ctx.rotate(-Math.PI / 4);
        ctx.fillText(label, 0, 0);
        ctx.restore();
      }

      for (let i = 0; i <= 5; i++) {
        const temp = minTemp + (i / 5) * (maxTemp - minTemp);
        const y = yScale(temp);
        ctx.beginPath();
        ctx.moveTo(padding - 6, y);
        ctx.lineTo(padding, y);
        ctx.stroke();
        ctx.fillText(temp.toFixed(1) + ' °C', 8, y + 4);
      }

      let colorIndex = 0;
      for (const [room, points] of rooms) {
        ctx.strokeStyle = colors[colorIndex % colors.length];
        ctx.lineWidth = 2;
        ctx.beginPath();
        points.forEach((point, index) => {
          const x = xScale(point.timestamp);
          const y = yScale(point.temperature);
          if (index === 0) {
            ctx.moveTo(x, y);
          } else {
            ctx.lineTo(x, y);
          }
        });
        ctx.stroke();
        colorIndex++;
      }

      renderLegend(rooms);
      renderRoomCharts(rooms);
    }

    async function fetchData(showStatus = true) {
      try {
        const res = await fetch('/api/data');
        if (!res.ok) {
          throw new Error('HTTP ' + res.status);
        }
        const data = await res.json();
        renderChart(data);
        renderTable(data);
        const status = document.getElementById('data-status');
        if (showStatus) {
          status.textContent = `Načteno ${data.length} záznamů.`;
        }
      } catch (error) {
        const status = document.getElementById('data-status');
        status.textContent = 'Nepodařilo se načíst data: ' + error.message;
      }
    }

    async function fetchTime() {
      try {
        const res = await fetch('/api/time');
        if (!res.ok) {
          throw new Error('HTTP ' + res.status);
        }
        const payload = await res.json();
        if (payload.epoch) {
          const date = new Date(payload.epoch * 1000);
          const localIso = new Date(date.getTime() - date.getTimezoneOffset() * 60000)
            .toISOString()
            .slice(0, 16);
          document.getElementById('time-input').value = localIso;
        }
      } catch (error) {
        console.warn('Čtení času selhalo:', error);
      }
    }

    document.getElementById('time-form').addEventListener('submit', async (event) => {
      event.preventDefault();
      const input = document.getElementById('time-input');
      const status = document.getElementById('time-status');
      try {
        const chosen = new Date(input.value);
        if (Number.isNaN(chosen.getTime())) {
          throw new Error('Neplatné datum/čas');
        }
        const epoch = Math.floor(chosen.getTime() / 1000);
        const res = await fetch('/api/time', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ epoch })
        });
        if (!res.ok) {
          throw new Error('HTTP ' + res.status);
        }
        status.textContent = 'Čas aktualizován.';
        await fetchData(false);
      } catch (error) {
        status.textContent = 'Aktualizace času selhala: ' + error.message;
      }
    });

    fetchTime();
    fetchData();
    setInterval(() => fetchData(false), 10000);
  </script>
</body>
</html>
)rawliteral;

void handleRoot() {
  server.send_P(200, "text/html", INDEX_HTML);
}

void sendJsonString(int code, const String &payload) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", payload);
}

void handleData() {
  sendJsonString(200, buildMeasurementsJson());
}

void handleTimeGet() {
  time_t now = time(nullptr);
  DynamicJsonDocument doc(128);
  doc["epoch"] = static_cast<long long>(now);
  doc["iso"] = isoFromTimestamp(now);
  String payload;
  serializeJson(doc, payload);
  sendJsonString(200, payload);
}

void handleTimePost() {
  if (server.method() != HTTP_POST) {
    sendJsonString(405, "{\"error\":\"Method Not Allowed\"}");
    return;
  }
  if (!server.hasArg("plain")) {
    sendJsonString(400, "{\"error\":\"Missing body\"}");
    return;
  }
  StaticJsonDocument<200> doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (err) {
    sendJsonString(400, "{\"error\":\"Invalid JSON\"}");
    return;
  }
  if (!doc.containsKey("epoch")) {
    sendJsonString(400, "{\"error\":\"Missing epoch\"}");
    return;
  }
  time_t epoch = doc["epoch"].as<long long>();
  struct timeval tv;
  tv.tv_sec = epoch;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  pruneOldMeasurements();
  saveAllMeasurements();
  resetSimulationClock(epoch);

  DynamicJsonDocument resp(128);
  resp["status"] = "ok";
  resp["epoch"] = static_cast<long long>(epoch);
  String payload;
  serializeJson(resp, payload);
  sendJsonString(200, payload);
}

void handlePush() {
  if (server.method() != HTTP_POST) {
    sendJsonString(405, "{\"error\":\"Method Not Allowed\"}");
    return;
  }
  if (!server.hasArg("plain")) {
    sendJsonString(400, "{\"error\":\"Missing body\"}");
    return;
  }
  StaticJsonDocument<256> doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (err) {
    sendJsonString(400, "{\"error\":\"Invalid JSON\"}");
    return;
  }
  if (!doc.containsKey("room") || !doc.containsKey("temperature")) {
    sendJsonString(400, "{\"error\":\"room and temperature are required\"}");
    return;
  }
  const char *room_raw = doc["room"].as<const char *>();
  float temperature = doc["temperature"].as<float>();
  time_t timestamp = 0;
  if (doc.containsKey("timestamp")) {
    timestamp = doc["timestamp"].as<long long>();
  }
  if (timestamp <= 0) {
    timestamp = time(nullptr);
  }
  Measurement measurement{String(room_raw), timestamp, temperature};
  addMeasurement(measurement);

  DynamicJsonDocument resp(128);
  resp["status"] = "ok";
  resp["saved"] = true;
  resp["timestamp"] = static_cast<long long>(timestamp);
  String payload;
  serializeJson(resp, payload);
  sendJsonString(200, payload);
}

void handleNotFound() {
  sendJsonString(404, "{\"error\":\"Not Found\"}");
}

void setupAccessPoint() {
  WiFi.mode(WIFI_AP);
  WiFi.softAP(kApSsid, kApPassword, 1, false, kApMaxConnections);
  IPAddress ip = WiFi.softAPIP();
  Serial.print(F("Access point running at http://"));
  Serial.println(ip);
  Serial.print(F("SSID: "));
  Serial.println(kApSsid);
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println(F("Booting ESP32 Room Logger"));

  if (!SPIFFS.begin(true)) {
    Serial.println(F("Failed to mount SPIFFS"));
  }

  loadMeasurements();
  prepareSimulatedRooms();
  setupAccessPoint();

  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/data", HTTP_GET, handleData);
  server.on("/api/time", HTTP_GET, handleTimeGet);
  server.on("/api/time", HTTP_POST, handleTimePost);
  server.on("/api/push", HTTP_POST, handlePush);
  server.onNotFound(handleNotFound);
  server.begin();
  Serial.println(F("HTTP server started"));
}

void loop() {
  updateSimulation();
  server.handleClient();
}

}  // namespace
