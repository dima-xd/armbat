// Revival: weather. Included by guest_gles.cpp, inside its anonymous namespace. GL thread only, but for the sound.
//
// The world's shaders get one array of vectors (rioAir): the colour and density of the air, the light under the clouds, the light of the sky for the sea,
// lamps, wetness and rain, and the way back from the screen to the place in the world. Clouds and rain are drawn between the world and the buttons, where
// the game hands over its camera (glPixelStorei 0x5249000b, struct look in tools/mod/mod.c).
//
// There are no kinds of weather, only clouds, rain, fog and wind, each on its way to somewhere at its own pace. A front of some minutes says where to,
// and changes its mind a little all the time. files/rio_weather: auto (or nothing), off, or four numbers for clouds, rain, fog and wind, 0 to 1.
namespace rio_weather {

struct Sky { float cover, rain, fog, wind; };
// 0-35 the air; from 36 on four pairs of headlights, two vectors each: place seen from the camera and strength (0 = no more), way and half the distance between the two
float clean_air = 1;                        // files/rio_look, the eighth number: 0 = haze as before
float air[108] = {1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
//     0 colour + 1/cm, 1 light + most, 2 sky's light + seconds, 3 lamps, wet, rain now, seconds, 4-7 screen to world seen from the camera, 8 camera on a 40 m grid
unsigned stamp = 1;                                                    // moves on with every picture: a program gets the numbers once in each
Sky now{0.25f, 0, 0, 0.3f}, to{0.25f, 0, 0, 0.3f}, front{0.25f, 0, 0, 0.3f};
float wet = 0, dark = 0, shade = 0, gust = 1;
float flash = 0, covered = 0, drift = 0;
float beams[33] = {};     // from the game (tools/mod/mod.c, headlights()): how many, then eight numbers each, places of the world
bool indoors = false;   // inside a house: no drops (they fell in the nightclub, 28 Dec)
bool off = false;
std::mt19937 dice{std::random_device{}()};
std::atomic<float> loud{0.0f};                                         // rain for the ear
std::atomic<float> windy{0.0f};
std::atomic<float> thunder{0.0f};
std::atomic<long long> alive{0};

long long Millis() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// Rain, wind and thunder are recordings: files/rain.bank ("RIOS", count, then place and length of each: light rain, heavy rain, rain on a car's roof, wind, thunder and more
// thunder; 48 kHz stereo 16 bit; the first four are loops), brought by the app. Made-up drops sounded "like bells", made-up hiss "horrible" (the user, 23 Dec). No file, no sound.
// The stream ends when it has been quiet for 3 s.
struct Sound {
    using Callback = int (*)(void*, void*, void*, int);
    void* lib = nullptr;
    std::atomic<bool> running{false};
    void* stream = nullptr;
    struct Clip { const std::int16_t* data = nullptr; std::uint32_t frames = 0, at = 0; } clips[8];
    std::uint32_t count = 0;
    float rain = 0, wind = 0, strike = 0, roof = 0, dull[2] = {};
    std::uint32_t crack = 0, turn = 0;
    bool cracking = false;
    int quiet = 0;
    float soft[4] = {};
    bool hard = false;                                                 // files/rio_roof exists: the roof as up to build 103
    bool Load() {
        if (count != 0) return true;
        const int fd = open(RioFile("rain.bank").c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat st{};
        const std::size_t size = fstat(fd, &st) == 0 ? static_cast<std::size_t>(st.st_size) : 0;
        void* map = size > 72 ? mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
        close(fd);
        if (map == MAP_FAILED) return false;
        const auto* head = static_cast<const std::uint32_t*>(map);
        const std::uint32_t n = head[1];
        if (std::memcmp(map, "RIOS", 4) != 0 || n < 5 || n > 8) { munmap(map, size); return false; }
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::uint32_t from = head[2 + 2 * i], frames = head[3 + 2 * i];
            if (frames == 0 || static_cast<std::uint64_t>(from + std::uint64_t{frames}) * 4 > size) { munmap(map, size); return false; }
            clips[i].data = static_cast<const std::int16_t*>(map) + 2 * static_cast<std::size_t>(from); clips[i].frames = frames;
        }
        hard = access(RioFile("rio_roof").c_str(), F_OK) == 0;
        count = n;
        return true;
    }
    // want: 0 to 1; covered: he sits in a car, so the drops are on its roof and the street is dull
    void Make(float* out, int frames, float want, float want_wind, float want_roof) {
        constexpr float k = 1.0f / 32768.0f;
        for (int i = 0; i < frames; ++i) {
            rain += (want - rain) * 0.00002f; wind += (want_wind - wind) * 0.00001f; roof += (want_roof - roof) * 0.00006f;
            // the clips are at -23 dB: a shower is heard at about -42, a downpour at -29
            const float light = 0.13f * std::min(1.0f, rain * 2.2f) * (1.0f - 0.6f * rain), heavy = rain > 0.3f ? 0.50f * (rain - 0.3f) * (rain - 0.3f) * 2.04f : 0.0f;
            const float gain[4] = {light, heavy, (hard ? 0.42f : 0.80f) * std::min(1.0f, rain * 1.3f) * roof, 0.55f * wind * wind};
            float v[2] = {}, street[2] = {};
            for (int c = 0; c < 4; ++c) {
                Clip& clip = clips[c];
                const std::int16_t* at = clip.data + 2 * static_cast<std::size_t>(clip.at);
                if (gain[c] > 0.0001f) for (int s = 0; s < 2; ++s) {
                    float x = static_cast<float>(at[s]) * k;
                    // The roof recording is all hard knocks (peaks 21 dB over its mean): darker and rounded off, 5 dB quieter in all ("too harsh", 24 Dec).
                    if (c == 2 && !hard) { soft[s] += (x - soft[s]) * 0.111f; soft[2 + s] += (soft[s] - soft[2 + s]) * 0.111f; x = soft[2 + s] / (1.0f + std::fabs(soft[2 + s]) * 20.5f); }
                    (c < 2 ? street : v)[s] += x * gain[c];
                }
                if (++clip.at >= clip.frames) clip.at = 0;
            }
            for (int s = 0; s < 2; ++s) { dull[s] += (street[s] - dull[s]) * 0.09f; v[s] += street[s] + (dull[s] * 0.8f - street[s]) * roof; }
            if (cracking) {
                const Clip& clip = clips[4 + turn];
                for (int s = 0; s < 2; ++s) v[s] += static_cast<float>(clip.data[2 * static_cast<std::size_t>(crack) + static_cast<std::size_t>(s)]) * k * strike * (0.62f - 0.22f * roof);
                if (++crack >= clip.frames) cracking = false;
            }
            out[2 * i] = v[0]; out[2 * i + 1] = v[1];
        }
    }
    static int Fill(void*, void* user, void* data, int frames) {
        Sound& s = *static_cast<Sound*>(user);
        const bool here = Millis() - alive.load(std::memory_order_relaxed) < 400;          // the game is paused or in the background: silence
        if (const float bang = thunder.exchange(0.0f, std::memory_order_relaxed); bang > 0 && here) { s.turn = (s.turn + 1) % (s.count - 4); s.crack = 0; s.strike = bang; s.cracking = true; }
        if (!here) s.cracking = false;
        if (!here) { s.rain *= 0.7f; s.wind *= 0.7f; }
        s.Make(static_cast<float*>(data), frames, here ? loud.load(std::memory_order_relaxed) : 0.0f, here ? windy.load(std::memory_order_relaxed) : 0.0f, rio_vehicle.load(std::memory_order_relaxed) != 0 ? 1.0f : 0.0f);
        s.quiet = s.rain < 0.004f && s.wind < 0.05f && !s.cracking ? s.quiet + frames : 0;
        if (s.quiet > 48000 * 3) { s.running.store(false, std::memory_order_release); return 1; }
        return 0;
    }
    template <typename T> T Get(const char* name) { return reinterpret_cast<T>(dlsym(lib, name)); }
    void Start() {
        if (running.load(std::memory_order_acquire) || !Load()) return;
        if (lib == nullptr) lib = dlopen("libaaudio.so", RTLD_NOW);
        if (lib == nullptr) return;
        if (stream != nullptr) { if (auto close = Get<int (*)(void*)>("AAudioStream_close")) close(stream); stream = nullptr; }
        void* builder = nullptr;
        const auto create = Get<int (*)(void**)>("AAudio_createStreamBuilder");
        const auto format = Get<void (*)(void*, int)>("AAudioStreamBuilder_setFormat");
        const auto channels = Get<void (*)(void*, int)>("AAudioStreamBuilder_setChannelCount");
        const auto rate = Get<void (*)(void*, int)>("AAudioStreamBuilder_setSampleRate");
        const auto callback = Get<void (*)(void*, Callback, void*)>("AAudioStreamBuilder_setDataCallback");
        const auto open = Get<int (*)(void*, void**)>("AAudioStreamBuilder_openStream");
        const auto start = Get<int (*)(void*)>("AAudioStream_requestStart");
        const auto done = Get<int (*)(void*)>("AAudioStreamBuilder_delete");
        if (!create || !format || !channels || !rate || !callback || !open || !start || !done || create(&builder) != 0) return;
        format(builder, 2 /* float */); channels(builder, 2); rate(builder, 48000); callback(builder, &Sound::Fill, this);
        quiet = 0; rain = wind = 0; cracking = false;
        if (open(builder, &stream) == 0 && stream != nullptr) { running.store(true, std::memory_order_release); if (start(stream) != 0) running.store(false); }
        done(builder);
    }
};
Sound sound;

float Between(float a, float b) { return std::uniform_real_distribution<float>(a, b)(dice); }
void Choose(float seconds) {
    static float left = 0, look = 0, again = 0;
    static std::string asked;
    static bool first = true;
    look -= seconds;
    if (look <= 0) {
        look = 1;
        std::string text;
        if (std::FILE* f = std::fopen(RioFile("rio_weather").c_str(), "r")) {
            char line[64] = {};
            if (std::fgets(line, sizeof(line), f) != nullptr) text = line;
            std::fclose(f);
        }
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
        if (text == "auto") text.clear();
        if (text != asked) { asked = text; left = again = 0; ARMBAT_LOG_INFO("RioWeather", "asked for: %s", text.empty() ? "auto" : text.c_str()); }
        off = asked == "off";
    }
    left -= seconds;
    again -= seconds;
    if (left <= 0) {
        float v[4];
        if (!asked.empty()) {
            left = 1e9f;
            if (std::sscanf(asked.c_str(), "%f %f %f %f", v, v + 1, v + 2, v + 3) == 4) front = {std::clamp(v[0], 0.0f, 1.0f), std::clamp(v[1], 0.0f, 1.0f), std::clamp(v[2], 0.0f, 1.0f), std::clamp(v[3], 0.0f, 1.0f)};
        } else {
            const float r = first ? 0.0f : Between(0, 1);                                  // a game begins in the sun; seven of ten fronts are sunny
            const bool was_wet = front.rain > 0.1f;
            first = false;
            left = Between(150, 420);
            if (r < 0.40f) front = {Between(0.08f, 0.40f), 0, was_wet ? Between(0.05f, 0.25f) : 0.0f, Between(0.05f, 0.5f)};
            else if (r < 0.70f) front = {Between(0.38f, 0.66f), 0, 0, Between(0.15f, 0.75f)};
            else if (r < 0.79f) front = {Between(0.45f, 0.70f), Between(0.15f, 0.45f), 0, Between(0.1f, 0.6f)};             // a shower in the sun
            else if (r < 0.88f) front = {Between(0.82f, 1.0f), Between(0.0f, 0.35f), Between(0.05f, 0.45f), Between(0.0f, 0.5f)};  // grey, with or without drizzle
            else if (r < 0.94f) front = {1.0f, Between(0.45f, 0.85f), Between(0.1f, 0.4f), Between(0.3f, 0.9f)};
            else if (r < 0.97f) front = {1.0f, Between(0.9f, 1.0f), Between(0.2f, 0.4f), Between(0.85f, 1.0f)};
            else front = {Between(0.2f, 0.9f), Between(0, 1) < 0.3f ? 0.2f : 0.0f, Between(0.55f, 1.0f), Between(0.0f, 0.15f)};
            if (front.rain > 0.4f) left *= 0.6f;
            ARMBAT_LOG_INFO("RioWeather", "clouds %.2f rain %.2f fog %.2f wind %.2f for %.0f s", static_cast<double>(front.cover), static_cast<double>(front.rain), static_cast<double>(front.fog), static_cast<double>(front.wind), static_cast<double>(left));
        }
        again = 0;
    }
    if (again <= 0) {                                                                     // within a front nothing stands still
        again = Between(12, 45);
        const auto about = [](float v, float by) { return v <= 0 ? 0.0f : std::clamp(v + Between(-by, by), 0.0f, 1.0f); };
        to = {about(front.cover, 0.12f), about(front.rain, 0.10f + 0.25f * front.rain), about(front.fog, 0.10f), about(front.wind, 0.20f)};
    }
}

bool Inverse(const float* m, double* out) {
    double a[4][8];
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 8; ++c) a[r][c] = c < 4 ? static_cast<double>(m[c * 4 + r]) : (c - 4 == r ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c) {
        int best = c;
        for (int r = c + 1; r < 4; ++r) if (std::fabs(a[r][c]) > std::fabs(a[best][c])) best = r;
        if (std::fabs(a[best][c]) < 1e-12) return false;
        for (int k = 0; k < 8; ++k) std::swap(a[c][k], a[best][k]);
        const double d = a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] /= d;
        for (int r = 0; r < 4; ++r) if (r != c) { const double f = a[r][c]; for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k]; }
    }
    for (int c = 0; c < 4; ++c) for (int r = 0; r < 4; ++r) out[c * 4 + r] = a[r][c + 4];
    return true;
}

// Once a picture. sky = the light on the sky at this hour, 1 = noon (tools/sky).
void Step(const float* sky, float lamps, bool roof, bool room, const float* cam, const float* view, const float* proj) {
    static long long last = Millis();
    static float seconds = 0;
    const long long t = Millis();
    const float dt = std::min(static_cast<float>(t - last) * 0.001f, 0.1f);
    last = t;
    seconds = std::fmod(seconds + dt, 1000.0f);
    alive.store(t, std::memory_order_relaxed);
    Choose(dt);
    const auto go = [dt](float& v, float want, float up, float down) { v += std::clamp(want - v, -dt / down, dt / up); };
    const float fast = off ? 0.05f : 1.0f;
    go(now.cover, off ? 0 : to.cover, 45, 55 * fast);
    go(now.rain, off ? 0 : now.cover > 0.42f ? to.rain : 0, 28, 20 * fast);                 // the clouds come first
    go(now.fog, off ? 0 : to.fog, 60, 60 * fast);
    go(now.wind, off ? 0 : to.wind, 15, 20);
    gust = 1.0f + now.wind * 0.35f * (std::sin(seconds * 0.71f) * 0.6f + std::sin(seconds * 1.93f + 1.0f) * 0.4f);
    // a cloud before the sun: the light goes and comes back, with broken clouds and wind most
    const float broken = std::clamp(now.cover * 2.2f, 0.0f, 1.0f) * std::clamp((1.0f - now.cover) * 3.0f, 0.0f, 1.0f), wave = std::sin(drift * 0.11f) + 0.7f * std::sin(drift * 0.27f + 2.0f);
    go(shade, wave > 0.35f && !off ? broken : 0.0f, 4, 4);
    const float grey_sky = std::clamp((now.cover - 0.62f) / 0.38f, 0.0f, 1.0f);
    dark = std::min(1.0f, grey_sky * (0.34f + 0.42f * now.rain + 0.24f * now.rain * now.wind) + 0.24f * shade);
    const float dry = covered > 0.5f ? 0.0f : 1.0f;
    go(wet, now.rain > 0.06f ? std::min(1.0f, 0.35f + now.rain * 1.1f) : 0.0f, 22, 200 * (off ? 0.02f : 1.0f));          // the streets dry slowly
    covered += std::clamp((roof ? 1.0f : 0.0f) - covered, -dt * 3, dt * 3);
    indoors = room;
    rio_sound::hall = room ? 0.25f : 0.75f * covered;
    drift = std::fmod(drift + dt * (0.25f + 2.2f * now.wind), 40000.0f);
    if (now.rain > 0.72f && now.wind > 0.6f && !off) {
        static float next = 5;
        if ((next -= dt) <= 0) { next = Between(9, 32); flash = 1; thunder.store((roof || room ? 0.35f : 0.8f) * Between(0.4f, 1.0f), std::memory_order_relaxed); }
    }
    flash = flash > 0.01f ? flash * std::exp(-dt * (flash > 0.6f ? 9.0f : 4.0f)) : 0;
    loud.store(std::min(1.0f, now.rain * gust) * (room ? 0.0f : roof ? 0.4f : 1.0f), std::memory_order_relaxed);
    windy.store(std::clamp(now.wind * gust - 0.35f, 0.0f, 1.0f) * (room ? 0.0f : roof ? 0.2f : 0.8f), std::memory_order_relaxed);
    if (now.rain > 0.03f || now.wind > 0.5f || flash > 0.5f) sound.Start();

    const float grey = std::min(1.0f, grey_sky + now.fog), low = 1.0f - 0.36f * dark;
    const float clear[3] = {0.66f, 0.80f, 0.93f}, dull[3] = {0.73f, 0.755f, 0.78f};
    for (int i = 0; i < 3; ++i) air[i] = sky[i] * (clear[i] + (dull[i] - clear[i]) * grey) * low + flash * 0.35f;
    const float thick = std::min(1.0f, now.fog + 0.22f * now.rain);
    // On a clear day three quarters of a mountain 600 m away was sky (his remark, 28 Dec 19:37: "I should see the mountains"): dry air now lets through what is within 2 km
    const float clear_day = std::log(1.0f / (52000.0f * std::pow(4.0f, clean_air)));
    air[3] = std::exp(clear_day + (std::log(1.0f / 6500.0f) - clear_day) * thick);
    air[7] = off || room ? 0.0f : 0.16f + 0.80f * std::min(1.0f, thick * 1.5f + 0.15f * grey_sky);
    const float under[3] = {0.62f, 0.67f, 0.75f};
    for (int i = 0; i < 3; ++i) air[4 + i] = room ? 1.0f : 1.0f + (under[i] - 1.0f) * dark + flash * 0.5f;
    for (int i = 0; i < 3; ++i) air[8 + i] = sky[i] * air[4 + i];
    air[12] = lamps;
    air[13] = room ? 0.0f : wet * (1.0f - 0.8f * covered);
    air[14] = room ? 0.0f : now.rain * (1.0f - covered) * dry;
    air[15] = seconds;
    // from the screen back to the place, seen from the camera: view without its shift, so that the numbers stay small
    float turn[16], both[16];
    std::memcpy(turn, view, sizeof(turn));
    turn[12] = turn[13] = turn[14] = 0;
    for (int c = 0; c < 4; ++c) for (int r = 0; r < 4; ++r) { both[c * 4 + r] = 0; for (int k = 0; k < 4; ++k) both[c * 4 + r] += proj[k * 4 + r] * turn[c * 4 + k]; }
    double back[16];
    if (Inverse(both, back)) for (int i = 0; i < 16; ++i) air[16 + i] = static_cast<float>(back[i]);
    else air[13] = air[14] = 0;
    for (int i = 0; i < 2; ++i) { air[32 + i] = std::fmod(cam[i], 4000.0f); if (air[32 + i] < 0) air[32 + i] += 4000.0f; }
    air[34] = cam[2];
    const int lit = room ? 0 : std::clamp(static_cast<int>(beams[0]), 0, 4);
    for (int i = 0; i < 4; ++i) {
        const float* b = beams + 1 + 8 * i; float* to = air + 36 + 8 * i;
        for (int k = 0; k < 3; ++k) { to[k] = i < lit ? b[k] - cam[k] : 0.0f; to[4 + k] = i < lit ? b[4 + k] : 0.0f; }
        to[3] = i < lit ? b[3] : 0.0f; to[7] = i < lit ? b[7] : 0.0f;
    }
    ++stamp;
}

unsigned Shader(unsigned kind_of, const char* text) {
    static const auto create = Gl<unsigned (*)(unsigned)>("glCreateShader");
    static const auto source = Gl<void (*)(unsigned, int, const char* const*, const int*)>("glShaderSource");
    static const auto compile = Gl<void (*)(unsigned)>("glCompileShader");
    const unsigned h = create(kind_of);
    source(h, 1, &text, nullptr);
    compile(h);
    return h;
}
unsigned Program(const char* vs, const char* fs, const char* what) {
    static const auto program = Gl<unsigned (*)()>("glCreateProgram");
    static const auto attach = Gl<void (*)(unsigned, unsigned)>("glAttachShader");
    static const auto bind_name = Gl<void (*)(unsigned, unsigned, const char*)>("glBindAttribLocation");
    static const auto link = Gl<void (*)(unsigned)>("glLinkProgram");
    static const auto linked = Gl<void (*)(unsigned, unsigned, int*)>("glGetProgramiv");
    const unsigned p = program();
    attach(p, Shader(0x8B31, vs));
    attach(p, Shader(0x8B30, fs));
    bind_name(p, 0, "p");
    link(p);
    int ok = 0;
    linked(p, 0x8B82, &ok);
    ARMBAT_LOG_INFO("RioWeather", "%s shader %s", what, ok ? "ready" : "FAILED");
    return ok ? p : 0;
}

constexpr const char* kCloudVs = R"(attribute vec4 p; uniform mat4 V, P; uniform float far; varying highp vec3 dir;
void main(){ vec3 e = vec3(p.x / P[0][0], p.y / P[1][1], P[2][3]); dir = e * mat3(V[0].xyz, V[1].xyz, V[2].xyz); gl_Position = vec4(p.xy, far, 1.0); })";
constexpr const char* kCloudFs = R"(precision highp float; uniform sampler2D noise; uniform vec4 a, b, c; varying highp vec3 dir;
void main(){
  vec3 d = normalize(dir);
  float up = d.z, full = smoothstep(0.75, 1.0, b.w); if (up < (full > 0.0 ? -0.05 : 0.004)) discard; up = max(up, 0.0);
  vec2 u = d.xy / (up + 0.10) * 0.11 + c.xy;
  float n = texture2D(noise, u + vec2(a.w, a.w * 0.4)).r * 0.60 + texture2D(noise, u * 2.7 + vec2(a.w * 1.9, -a.w * 0.6)).g * 0.27 + texture2D(noise, u * 7.1 - vec2(a.w * 2.6, a.w)).b * 0.13;
  float shade = texture2D(noise, u + vec2(a.w + 0.012, a.w * 0.4 + 0.012)).r;
  float edge = 1.0 - b.w; float k = smoothstep(edge, edge + 0.30 - 0.12 * b.w, n);
  k = max(k, full * (0.80 + 0.2 * n));
  k *= mix(smoothstep(0.02, 0.22, up), 1.0, full);
  vec3 col = b.rgb * (0.80 + 0.42 * (n - shade) * 2.0 + 0.24 * (1.0 - k)) * mix(1.0, 0.70 + 0.55 * n, full);
  col = mix(col, a.rgb, full * smoothstep(0.30, 0.0, up));
  gl_FragColor = vec4(col, 1.0) * clamp(k, 0.0, 1.0) * c.z;
})";
// Fine rain (28 Dec: "not a fan of the droplets that I can see on my screen"): nothing within 3 m of the lens, soft edges and ends instead of white
// bars, not all drops equally bright, and more of them further away.
constexpr const char* kRainVs = R"(attribute vec4 p; uniform mat4 V, P; uniform vec4 cam; uniform vec4 fall; varying float k; varying vec2 at;
void main(){
  vec3 box = vec3(2400.0, 2400.0, 1400.0);
  vec3 v = vec3(fall.xy, -1.0);
  vec3 q = (fract(p.xyz - cam.xyz / box + v * fall.z * (0.85 + 0.3 * p.x) / box) - 0.5) * box;
  float side = mod(p.w, 2.0) * 2.0 - 1.0, top = floor(p.w * 0.5);
  float d = length(q);
  vec3 across = normalize(cross(v, q));
  vec3 w = cam.xyz + q - v * (top * (30.0 + 22.0 * p.y)) + across * side * (0.14 + d * 0.00085);
  k = (0.45 + 0.55 * p.z) * smoothstep(300.0, 620.0, d) * (1.0 - smoothstep(850.0, 1180.0, d));
  at = vec2(side, top);
  gl_Position = P * (V * vec4(w, 1.0));
})";
constexpr const char* kRainFs = R"(precision mediump float; uniform vec4 col; varying float k; varying vec2 at;
void main(){ float edge = 1.0 - at.x * at.x, along = smoothstep(0.0, 0.25, at.y) * (1.0 - at.y) * 1.6; gl_FragColor = vec4(col.rgb, 1.0) * (k * edge * along * col.a); })";

// Everything that the engine has set and we touch is put back, as in RioField.
void Draw(const float* cam, const float* view, const float* proj, bool sky_part) {
    static const auto get = Gl<void (*)(unsigned, int*)>("glGetIntegerv");
    static const auto is = Gl<unsigned char (*)(unsigned)>("glIsEnabled");
    static const auto enable = Gl<void (*)(unsigned)>("glEnable");
    static const auto disable = Gl<void (*)(unsigned)>("glDisable");
    static const auto use = Gl<void (*)(unsigned)>("glUseProgram");
    static const auto place = Gl<int (*)(unsigned, const char*)>("glGetUniformLocation");
    static const auto matrix = Gl<void (*)(int, int, unsigned char, const float*)>("glUniformMatrix4fv");
    static const auto vec4 = Gl<void (*)(int, float, float, float, float)>("glUniform4f");
    static const auto one = Gl<void (*)(int, float)>("glUniform1f");
    static const auto whole = Gl<void (*)(int, int)>("glUniform1i");
    static const auto bind = Gl<void (*)(unsigned, unsigned)>("glBindBuffer");
    static const auto on_attr = Gl<void (*)(unsigned)>("glEnableVertexAttribArray");
    static const auto off_attr = Gl<void (*)(unsigned)>("glDisableVertexAttribArray");
    static const auto attr = Gl<void (*)(unsigned, int, unsigned, unsigned char, int, const void*)>("glVertexAttribPointer");
    static const auto attr_is = Gl<void (*)(unsigned, unsigned, int*)>("glGetVertexAttribiv");
    static const auto attr_at = Gl<void (*)(unsigned, unsigned, void**)>("glGetVertexAttribPointerv");
    static const auto blend = Gl<void (*)(unsigned, unsigned, unsigned, unsigned)>("glBlendFuncSeparate");
    static const auto draw = Gl<void (*)(unsigned, int, int)>("glDrawArrays");
    static const auto depth_write = Gl<void (*)(unsigned char)>("glDepthMask");
    static const auto depth_how = Gl<void (*)(unsigned)>("glDepthFunc");
    static const auto unit = Gl<void (*)(unsigned)>("glActiveTexture");
    static const auto texture = Gl<void (*)(unsigned, unsigned)>("glBindTexture");
    static const auto textures = Gl<void (*)(int, unsigned*)>("glGenTextures");
    static const auto image = Gl<void (*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*)>("glTexImage2D");
    static const auto param = Gl<void (*)(unsigned, unsigned, int)>("glTexParameteri");
    static const auto mips = Gl<void (*)(unsigned)>("glGenerateMipmap");
    static const auto buffers = Gl<void (*)(int, unsigned*)>("glGenBuffers");
    static const auto fill = Gl<void (*)(unsigned, long, const void*, unsigned)>("glBufferData");
    static const auto align = Gl<void (*)(unsigned, int)>("glPixelStorei");
    if (get == nullptr || attr_is == nullptr || blend == nullptr || draw == nullptr || mips == nullptr || fill == nullptr) return;
    static bool bad = false;
    if (bad || (off && now.cover < 0.02f && now.rain < 0.02f)) return;
    static unsigned clouds = 0, drops = 0, noise = 0, quad = 0;
    static int cu[8], ru[6];
    constexpr int kDrops = 4200;
    int was_program = 0, array = 0, was_unit = 0, was_texture = 0;
    get(0x8B8D, &was_program); get(0x8894, &array); get(0x84E0, &was_unit);
    unit(0x84C7);
    get(0x8069, &was_texture);
    if (clouds == 0) {
        clouds = Program(kCloudVs, kCloudFs, "cloud");
        drops = Program(kRainVs, kRainFs, "rain");
        if (clouds == 0 || drops == 0) { bad = true; unit(static_cast<unsigned>(was_unit)); return; }
        const char* cn[] = {"V", "P", "far", "a", "b", "c", "noise"};
        for (int i = 0; i < 7; ++i) cu[i] = place(clouds, cn[i]);
        const char* rn[] = {"V", "P", "cam", "fall", "col"};
        for (int i = 0; i < 5; ++i) ru[i] = place(drops, rn[i]);
        // Noise that repeats: three layers of it in one picture of 256
        std::vector<unsigned char> px(256 * 256 * 4);
        std::mt19937 r{7};
        for (int ch = 0; ch < 4; ++ch) {
            std::vector<float> sum(256 * 256, 0.0f);
            float w = 0.5f, all = 0;
            for (int cells = ch == 0 ? 6 : 10; cells <= 160; cells *= 2, w *= 0.52f) {
                std::vector<float> g(static_cast<std::size_t>(cells * cells));
                for (float& v : g) v = std::uniform_real_distribution<float>(0, 1)(r);
                all += w;
                for (int y = 0; y < 256; ++y) for (int x = 0; x < 256; ++x) {
                    const float fx = static_cast<float>(x * cells) / 256.0f, fy = static_cast<float>(y * cells) / 256.0f;
                    const int ix = static_cast<int>(fx), iy = static_cast<int>(fy);
                    float tx = fx - static_cast<float>(ix), ty = fy - static_cast<float>(iy);
                    tx = tx * tx * (3 - 2 * tx); ty = ty * ty * (3 - 2 * ty);
                    const auto at = [&](int a, int b) { return g[static_cast<std::size_t>((b % cells) * cells + a % cells)]; };
                    const float lo = at(ix, iy) + (at(ix + 1, iy) - at(ix, iy)) * tx, hi = at(ix, iy + 1) + (at(ix + 1, iy + 1) - at(ix, iy + 1)) * tx;
                    sum[static_cast<std::size_t>(y * 256 + x)] += w * (lo + (hi - lo) * ty);
                }
            }
            float lowest = 9, highest = 0;
            for (float& v : sum) { v /= all; lowest = std::min(lowest, v); highest = std::max(highest, v); }
            for (std::size_t i = 0; i < sum.size(); ++i) px[i * 4 + static_cast<std::size_t>(ch)] = static_cast<unsigned char>(255.0f * (sum[i] - lowest) / (highest - lowest));
        }
        int was_align = 4;
        get(0x0CF5, &was_align);
        textures(1, &noise);
        texture(0x0DE1, noise);
        align(0x0CF5, 4);
        image(0x0DE1, 0, 0x1908, 256, 256, 0, 0x1908, 0x1401, px.data());
        mips(0x0DE1);
        param(0x0DE1, 0x2801, 0x2703); param(0x0DE1, 0x2800, 0x2601); param(0x0DE1, 0x2802, 0x2901); param(0x0DE1, 0x2803, 0x2901);
        align(0x0CF5, was_align);
        std::vector<float> v = {-1, -1, 0, 0, 3, -1, 0, 0, -1, 3, 0, 0};
        for (int i = 0; i < kDrops; ++i) {
            float q[3];
            for (float& x : q) x = std::uniform_real_distribution<float>(0, 1)(r);
            for (const float corner : {0.0f, 1.0f, 2.0f, 2.0f, 1.0f, 3.0f}) v.insert(v.end(), {q[0], q[1], q[2], corner});
        }
        buffers(1, &quad);
        bind(0x8892, quad);
        fill(0x8892, static_cast<long>(v.size() * sizeof(float)), v.data(), 0x88E4);
    }
    int src_rgb = 0, dst_rgb = 0, src_a = 0, dst_a = 0, mask = 0, how = 0, a_on = 0, a_size = 0, a_type = 0, a_norm = 0, a_stride = 0, a_buffer = 0;
    void* a_ptr = nullptr;
    get(0x80C9, &src_rgb); get(0x80C8, &dst_rgb); get(0x80CB, &src_a); get(0x80CA, &dst_a); get(0x0B72, &mask); get(0x0B74, &how);
    attr_is(0, 0x8622, &a_on); attr_is(0, 0x8623, &a_size); attr_is(0, 0x8625, &a_type); attr_is(0, 0x886A, &a_norm); attr_is(0, 0x8624, &a_stride); attr_is(0, 0x889F, &a_buffer);
    attr_at(0, 0x8645, &a_ptr);
    const bool b_on = is(0x0BE2) != 0, d_on = is(0x0B71) != 0, c_on = is(0x0B44) != 0, s_on = is(0x0C11) != 0, st_on = is(0x0B90) != 0;
    enable(0x0BE2); enable(0x0B71); disable(0x0B44); disable(0x0C11); disable(0x0B90);
    depth_write(0);
    depth_how(0x0203 /* LEQUAL */);
    blend(1, 0x0303, 0, 1);
    bind(0x8892, quad);
    on_attr(0);
    attr(0, 4, 0x1406, 0, 16, nullptr);
    texture(0x0DE1, noise);
    if (sky_part && now.cover > 0.01f) {
        use(clouds);
        matrix(cu[0], 1, 0, view); matrix(cu[1], 1, 0, proj);
        one(cu[2], 0.99995f);          // the dome leaves no depth (mod.c, dome_begins): behind every house, in front of the empty sky
        vec4(cu[3], air[0], air[1], air[2], drift * 0.00075f);
        const float day = 1.06f - 0.50f * dark;
        vec4(cu[4], air[8] / air[4] * day + flash * 0.6f, air[9] / air[5] * day + flash * 0.6f, air[10] / air[6] * day + flash * 0.7f, now.cover);
        vec4(cu[5], cam[0] * 1.2e-6f, cam[1] * 1.2e-6f, 1.0f, 0);
        whole(cu[6], 7);
        draw(4, 0, 3);
    }
    const float rain = indoors ? 0.0f : std::min(1.0f, now.rain * gust) * (1.0f - covered);
    if (!sky_part && rain > 0.02f) {
        use(drops);
        matrix(ru[0], 1, 0, view); matrix(ru[1], 1, 0, proj);
        vec4(ru[2], cam[0], cam[1], cam[2], 0);
        static float fallen = 0;
        static long long last = Millis();
        const long long t = Millis();
        fallen = std::fmod(fallen + std::min(static_cast<float>(t - last), 100.0f) * 1.25f, 660000.0f);      // 12.5 m a second
        last = t;
        vec4(ru[3], 0.03f + 0.42f * now.wind, 0.02f + 0.18f * now.wind, fallen, 0);
        vec4(ru[4], 0.25f + 0.6f * air[0], 0.27f + 0.6f * air[1], 0.30f + 0.6f * air[2], 0.30f + 0.16f * rain);
        draw(4, 3, static_cast<int>(static_cast<float>(kDrops) * std::min(1.0f, 0.10f + rain)) * 6);
    }
    texture(0x0DE1, static_cast<unsigned>(was_texture));
    unit(static_cast<unsigned>(was_unit));
    bind(0x8892, static_cast<unsigned>(a_buffer));
    if (a_size >= 1 && a_size <= 4 && a_type != 0) attr(0, a_size, static_cast<unsigned>(a_type), static_cast<unsigned char>(a_norm), a_stride, a_ptr);
    if (a_on == 0) off_attr(0);
    bind(0x8892, static_cast<unsigned>(array));
    use(static_cast<unsigned>(was_program));
    blend(static_cast<unsigned>(src_rgb), static_cast<unsigned>(dst_rgb), static_cast<unsigned>(src_a), static_cast<unsigned>(dst_a));
    depth_write(static_cast<unsigned char>(mask != 0));
    depth_how(static_cast<unsigned>(how));
    if (!b_on) disable(0x0BE2);
    if (d_on) enable(0x0B71); else disable(0x0B71);
    if (c_on) enable(0x0B44);
    if (s_on) enable(0x0C11);
    if (st_on) enable(0x0B90);
}

// The mark on the one he is locked on (mod.c, cursor()): a thin ring that is also the health bar, four ticks that close in as the lock takes hold, a dot in the middle, a short cross
// when he is hit. White = the game picked, amber = locked by hand, red ticks = that one is after him. Always the same size on the glass but a little larger near by.
constexpr const char* kMarkVs = R"(attribute vec4 p; uniform mat4 V, P; uniform vec4 at, size; varying vec2 q;
void main(){ q = p.xy; vec4 c = P * (V * vec4(at.xyz, 1.0)); c.xy += p.xy * size.xy * c.w; gl_Position = c; })";
constexpr const char* kMarkFs = R"(precision highp float; varying vec2 q; uniform vec4 state, tick;
float line(float d, float w){ return 1.0 - smoothstep(w, w + 1.4 / tick.a, abs(d)); }
void main(){
  float r = length(q), turn = atan(q.x, q.y) / 6.2831853; if (turn < 0.0) turn += 1.0;
  float hp = state.x, in_ = state.y, hit = state.z, px = 1.0 / tick.a;
  float ring = line(r - 0.58, 1.3 * px), edge = line(r - 0.58, 3.0 * px);
  vec3 life = hp > 0.5 ? mix(vec3(0.95, 0.80, 0.25), vec3(0.45, 0.90, 0.45), hp * 2.0 - 1.0) : mix(vec3(0.95, 0.25, 0.20), vec3(0.95, 0.80, 0.25), hp * 2.0);
  float full = step(turn, hp);
  float swing = (1.0 - in_) * 0.9; mat2 m = mat2(cos(swing), sin(swing), -sin(swing), cos(swing)); vec2 t = abs(m * q);
  float a = max(t.x, t.y), b = min(t.x, t.y), from = 0.68 + 0.16 * (1.0 - in_) - 0.05 * hit;
  float along = smoothstep(from - px, from, a) * (1.0 - smoothstep(from + 0.13, from + 0.13 + px, a));
  float ticks = along * line(b, 1.5 * px), under = along * line(b, 3.0 * px);
  float dot_ = 1.0 - smoothstep(2.2 * px, 3.4 * px, r), dark = 1.0 - smoothstep(3.6 * px, 5.0 * px, r);
  float x = line(abs(q.x) - abs(q.y), 1.8 * px) * smoothstep(0.20, 0.22, r) * (1.0 - smoothstep(0.42, 0.44, r)) * hit;
  float shade = max(max(edge * 0.45, under * 0.55), dark * 0.5);
  vec3 col = life * ring * full + vec3(1.0) * ring * (1.0 - full) * 0.28; float al = ring * mix(0.28, 1.0, full);
  col = mix(col, tick.rgb, ticks); al = max(al, ticks); col = mix(col, vec3(1.0), max(dot_, x)); al = max(al, max(dot_, x));
  float all = (al + shade * (1.0 - al)) * in_ * state.w; gl_FragColor = vec4(col * in_ * state.w, all); })";

void Mark(const std::byte* raw) {
    struct { std::uint32_t who; float at[3], hp; std::uint32_t how; float view[16], proj[16]; } d;
    static_assert(sizeof(d) == 152);
    std::memcpy(&d, raw, sizeof(d));
    static std::uint32_t who = 0;
    static long long since = 0, struck = 0;
    static float hp = 1, shown = 1;
    const long long t = Millis();
    static long long last = 0;
    if (d.who == 0) return;
    if (d.who != who || t - last > 250) { who = d.who; since = t; struck = 0; hp = shown = d.hp; }
    last = t;
    if (d.hp < hp - 0.001f) struck = t;
    hp = d.hp;
    shown += (hp - shown) * 0.18f;
    static const auto get = Gl<void (*)(unsigned, int*)>("glGetIntegerv");
    static const auto is = Gl<unsigned char (*)(unsigned)>("glIsEnabled");
    static const auto enable = Gl<void (*)(unsigned)>("glEnable");
    static const auto disable = Gl<void (*)(unsigned)>("glDisable");
    static const auto use = Gl<void (*)(unsigned)>("glUseProgram");
    static const auto place = Gl<int (*)(unsigned, const char*)>("glGetUniformLocation");
    static const auto matrix = Gl<void (*)(int, int, unsigned char, const float*)>("glUniformMatrix4fv");
    static const auto vec4 = Gl<void (*)(int, float, float, float, float)>("glUniform4f");
    static const auto bind = Gl<void (*)(unsigned, unsigned)>("glBindBuffer");
    static const auto on_attr = Gl<void (*)(unsigned)>("glEnableVertexAttribArray");
    static const auto off_attr = Gl<void (*)(unsigned)>("glDisableVertexAttribArray");
    static const auto attr = Gl<void (*)(unsigned, int, unsigned, unsigned char, int, const void*)>("glVertexAttribPointer");
    static const auto attr_is = Gl<void (*)(unsigned, unsigned, int*)>("glGetVertexAttribiv");
    static const auto attr_at = Gl<void (*)(unsigned, unsigned, void**)>("glGetVertexAttribPointerv");
    static const auto blend = Gl<void (*)(unsigned, unsigned, unsigned, unsigned)>("glBlendFuncSeparate");
    static const auto draw = Gl<void (*)(unsigned, int, int)>("glDrawArrays");
    static const auto buffers = Gl<void (*)(int, unsigned*)>("glGenBuffers");
    static const auto fill = Gl<void (*)(unsigned, long, const void*, unsigned)>("glBufferData");
    static bool bad = false;
    static unsigned prog = 0, quad = 0;
    static int u[5];
    if (bad || get == nullptr || attr_is == nullptr || blend == nullptr || fill == nullptr) return;
    int was_program = 0, array = 0, view[4] = {0, 0, 1, 1};
    get(0x8B8D, &was_program); get(0x8894, &array); get(0x0BA2, view);
    if (prog == 0) {
        prog = Program(kMarkVs, kMarkFs, "mark");
        if (prog == 0) { bad = true; return; }
        const char* n[] = {"V", "P", "at", "size", "state"};
        for (int i = 0; i < 5; ++i) u[i] = place(prog, n[i]);
        const float v[] = {-1, -1, 0, 0, 1, -1, 0, 0, -1, 1, 0, 0, 1, 1, 0, 0};
        buffers(1, &quad);
        bind(0x8892, quad);
        fill(0x8892, static_cast<long>(sizeof(v)), v, 0x88E4);
    }
    int src_rgb = 0, dst_rgb = 0, src_a = 0, dst_a = 0, a_on = 0, a_size = 0, a_type = 0, a_norm = 0, a_stride = 0, a_buffer = 0;
    void* a_ptr = nullptr;
    get(0x80C9, &src_rgb); get(0x80C8, &dst_rgb); get(0x80CB, &src_a); get(0x80CA, &dst_a);
    attr_is(0, 0x8622, &a_on); attr_is(0, 0x8623, &a_size); attr_is(0, 0x8625, &a_type); attr_is(0, 0x886A, &a_norm); attr_is(0, 0x8624, &a_stride); attr_is(0, 0x889F, &a_buffer);
    attr_at(0, 0x8645, &a_ptr);
    const bool b_on = is(0x0BE2) != 0, d_on = is(0x0B71) != 0, c_on = is(0x0B44) != 0, s_on = is(0x0C11) != 0, st_on = is(0x0B90) != 0;
    enable(0x0BE2); disable(0x0B71); disable(0x0B44); disable(0x0C11); disable(0x0B90);
    blend(1, 0x0303, 0, 1);
    bind(0x8892, quad);
    on_attr(0);
    attr(0, 4, 0x1406, 0, 16, nullptr);
    use(prog);
    const float depth = -(d.view[2] * d.at[0] + d.view[6] * d.at[1] + d.view[10] * d.at[2] + d.view[14]), metres = std::max(1.0f, std::fabs(depth) * 0.01f);
    const float grow = std::clamp(9.0f / metres, 0.0f, 1.0f), in = std::min(1.0f, static_cast<float>(t - since) / 170.0f), ease = 1 - (1 - in) * (1 - in);
    const float half = static_cast<float>(view[3]) * (0.030f + 0.022f * grow);                  // half the picture's side in points of the glass
    const float hit = struck != 0 ? std::max(0.0f, 1.0f - static_cast<float>(t - struck) / 220.0f) : 0.0f;
    matrix(u[0], 1, 0, d.view); matrix(u[1], 1, 0, d.proj);
    vec4(u[2], d.at[0], d.at[1], d.at[2], 0);
    vec4(u[3], 2 * half / static_cast<float>(std::max(1, view[2])), 2 * half / static_cast<float>(std::max(1, view[3])), 0, 0);
    vec4(u[4], shown, ease, hit, 0.95f);
    static const int u_tick = place(prog, "tick");
    if ((d.how & 1u) != 0) vec4(u_tick, 1.0f, 0.74f, 0.20f, half); else if ((d.how & 2u) != 0) vec4(u_tick, 0.98f, 0.34f, 0.27f, half); else vec4(u_tick, 0.96f, 0.96f, 0.94f, half);
    draw(5, 0, 4);
    bind(0x8892, static_cast<unsigned>(a_buffer));
    if (a_size >= 1 && a_size <= 4 && a_type != 0) attr(0, a_size, static_cast<unsigned>(a_type), static_cast<unsigned char>(a_norm), a_stride, a_ptr);
    if (a_on == 0) off_attr(0);
    bind(0x8892, static_cast<unsigned>(array));
    use(static_cast<unsigned>(was_program));
    blend(static_cast<unsigned>(src_rgb), static_cast<unsigned>(dst_rgb), static_cast<unsigned>(src_a), static_cast<unsigned>(dst_a));
    if (!b_on) disable(0x0BE2);
    if (d_on) enable(0x0B71);
    if (c_on) enable(0x0B44);
    if (s_on) enable(0x0C11);
    if (st_on) enable(0x0B90);
}

}  // namespace rio_weather
