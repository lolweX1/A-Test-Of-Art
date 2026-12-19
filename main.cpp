#include <SDL2/SDL.h>
#include <iostream>
#include <cmath>
#include <atomic>
#include <algorithm>
#include <vector>
#include <string>

// Build: g++ -std=c++17 -O2 synth.cpp -o synth $(sdl2-config --cflags --libs)
// Keys: A-K white, W E T Y U black, Z-row minor scale, [ ] octave, TAB settings, ESC quit

const double M_PI_CONSTANT = 3.14159265358979323846;
const double TWO_PI = 2.0 * M_PI_CONSTANT;
const int SAMPLE_RATE = 48000;

const int WINDOW_WIDTH = 900;
const int WINDOW_HEIGHT = 500;
const int PIANO_Y = 280;
const int PIANO_HEIGHT = 180;
const int KEY_WIDTH = 60;

// Shared State
std::atomic<int> currentOctave(4); // Default Octave 4 (Middle C = C4)
std::string activeNoteText = "NONE";
SDL_AudioDeviceID deviceId = 0;

// ---- Sound settings (only change these while the audio device is locked) ----
enum Waveform { PIANO, SINE, TRIANGLE, SQUARE, SAW, WAVE_COUNT };
const char* WAVE_NAMES[WAVE_COUNT] = { "PIANO", "SINE", "TRIANGLE", "SQUARE", "SAWTOOTH" };

struct Settings {
    int wave = PIANO;
    int volume = 60;     // %
    int tone = 70;       // % (low-pass filter brightness)
    int attackMs = 5;
    int decayMs = 3000;  // how long a held note rings (at middle C)
    int releaseMs = 150; // fade after the key is let go
};
Settings settings;

const int PARTIALS = 8;
const int TABLE_SIZE = 2048;
const int TABLE_LEVELS = 8; // level L holds harmonics up to 2^L
float wavetables[WAVE_COUNT][TABLE_LEVELS][TABLE_SIZE];

struct Voice {
    bool active = false;
    bool keyHeld = false;
    bool attacking = false;
    int keyId = -1;
    int wave = PIANO;
    int level = 0;                   // wavetable band
    double frequency = 0.0;
    double phase = 0.0;              // 0..1
    double envelope = 0.0;
    double decayMul = 1.0;
    double partialPhase[PARTIALS] = {0};
    double partialStep[PARTIALS] = {0};
    double partialAmp[PARTIALS] = {0};
    double partialMul[PARTIALS] = {0};
};

const int MAX_VOICES = 32;
Voice voices[MAX_VOICES];

// 12-TET Note offsets from C (0 = C, 1 = C#, 2 = D...)
const int WHITE_NOTE_OFFSETS[8] = { 0, 2, 4, 5, 7, 9, 11, 12 };
const int BLACK_NOTE_OFFSETS[5] = { 1, 3, 6, 8, 10 };
const std::string NOTE_NAMES[13] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B", "C" };

const SDL_Color TRAIL_COLORS[8] = {
    {230, 57, 70, 255}, {241, 153, 56, 255}, {254, 217, 91, 255}, {87, 204, 153, 255},
    {72, 149, 239, 255}, {114, 9, 183, 255}, {247, 37, 133, 255}, {230, 57, 70, 255}
};

struct LightTrail {
    int keyId;
    float x, y, width, height;
    bool isGrowing;
    SDL_Color color;
};
std::vector<LightTrail> lightTrails;

// 12-TET frequency, with A4 = 440 Hz (57 semitones above C0)
double getTunedFrequency(int semitoneOffset, int octave) {
    return 440.0 * std::pow(2.0, (octave * 12 + semitoneOffset - 57) / 12.0);
}

// Band-limited tables: each is built from sine harmonics, so high notes don't alias
void buildWavetables() {
    for (int w = SINE; w < WAVE_COUNT; ++w) {
        for (int l = 0; l < TABLE_LEVELS; ++l) {
            for (int s = 0; s < TABLE_SIZE; ++s) {
                double x = TWO_PI * s / TABLE_SIZE, sum = 0.0;
                for (int n = 1; n <= (1 << l); ++n) {
                    bool odd = n % 2 == 1;
                    if (w == SINE && n == 1) sum += std::sin(x);
                    if (w == TRIANGLE && odd)
                        sum += (n % 4 == 1 ? 1.0 : -1.0) * 8.0 / (M_PI_CONSTANT * M_PI_CONSTANT * n * n) * std::sin(n * x);
                    if (w == SQUARE && odd) sum += 2.5 / (M_PI_CONSTANT * n) * std::sin(n * x); // quieter: squares sound loud
                    if (w == SAW) sum += 1.4 / (M_PI_CONSTANT * n) * std::sin(n * x);
                }
                wavetables[w][l][s] = (float)sum;
            }
        }
    }
}

// Per-sample multiplier that fades a level to about 0.1% over the given time
double fadeMultiplier(double seconds) {
    return std::exp(std::log(0.001) / (seconds * SAMPLE_RATE));
}

void AudioSynthesizerCallback(void* userdata, Uint8* stream, int len) {
    float* fStream = (float*)stream;
    int sampleLength = len / sizeof(float);
    static double filterState = 0.0;

    double cutoff = 300.0 * std::pow(40.0, settings.tone / 100.0); // 300 Hz .. 12 kHz
    double filterCoef = 1.0 - std::exp(-TWO_PI * cutoff / SAMPLE_RATE);
    double attackStep = 1.0 / (std::max(2, settings.attackMs) * 0.001 * SAMPLE_RATE);
    double releaseMul = fadeMultiplier(settings.releaseMs * 0.001);
    double gain = 0.35 * settings.volume / 100.0;

    for (int i = 0; i < sampleLength; ++i) {
        float mixedSample = 0.0f;

        for (Voice& v : voices) {
            if (!v.active) continue;

            double tone = 0.0;
            if (v.wave == PIANO) {
                for (int p = 0; p < PARTIALS; ++p) {
                    tone += v.partialAmp[p] * std::sin(TWO_PI * v.partialPhase[p]);
                    v.partialPhase[p] += v.partialStep[p];
                    if (v.partialPhase[p] >= 1.0) v.partialPhase[p] -= 1.0;
                    v.partialAmp[p] *= v.partialMul[p]; // upper harmonics die first
                }
                tone *= 0.6;
            } else {
                double pos = v.phase * TABLE_SIZE;
                int a = (int)pos;
                const float* t = wavetables[v.wave][v.level];
                tone = t[a] + (t[(a + 1) % TABLE_SIZE] - t[a]) * (pos - a);
                v.phase += v.frequency / SAMPLE_RATE;
                if (v.phase >= 1.0) v.phase -= 1.0;
            }

            mixedSample += (float)(tone * v.envelope);

            if (!v.keyHeld) {
                v.envelope *= releaseMul;
            } else if (v.attacking) {
                v.envelope += attackStep;
                if (v.envelope >= 1.0) { v.envelope = 1.0; v.attacking = false; }
            } else {
                v.envelope *= v.decayMul;
            }
            if (!v.attacking && v.envelope < 0.0005) v.active = false;
        }

        filterState += filterCoef * (mixedSample - filterState);

        // Clean below 0.8, gently rounded above it so big chords never hard-clip
        double out = gain * filterState;
        double mag = std::abs(out);
        if (mag > 0.8) out = std::copysign(0.8 + 0.2 * std::tanh((mag - 0.8) / 0.2), out);
        fStream[i] = (float)out;
    }
}

void noteOff(int keyId) {
    SDL_LockAudioDevice(deviceId);
    for (Voice& v : voices) {
        if (v.active && v.keyId == keyId) { v.keyHeld = false; v.attacking = false; }
    }
    SDL_UnlockAudioDevice(deviceId);
}

void noteOn(int keyId, double freq) {
    noteOff(keyId); // let any old copy of this key fade out
    SDL_LockAudioDevice(deviceId);
    Voice* slot = &voices[0];
    for (Voice& v : voices) {
        if (!v.active) { slot = &v; break; }
        if (v.envelope < slot->envelope) slot = &v; // otherwise steal the quietest
    }
    Voice& v = *slot;
    v = Voice();
    v.active = v.keyHeld = v.attacking = true;
    v.keyId = keyId;
    v.wave = settings.wave;
    v.frequency = freq;

    while (v.level + 1 < TABLE_LEVELS && freq * (2 << v.level) < SAMPLE_RATE * 0.45) v.level++;

    // Higher notes ring for less time, like real strings
    double seconds = settings.decayMs * 0.001 * std::pow(261.63 / freq, 0.5);
    v.decayMul = fadeMultiplier(seconds);

    const double strength[PARTIALS] = { 1.0, 0.5, 0.3, 0.2, 0.12, 0.08, 0.05, 0.03 };
    for (int p = 0; p < PARTIALS; ++p) {
        int n = p + 1;
        double f = freq * n * std::sqrt(1.0 + 0.0004 * n * n); // string stiffness
        v.partialStep[p] = f / SAMPLE_RATE;
        v.partialAmp[p] = f < SAMPLE_RATE * 0.45 ? strength[p] : 0.0;
        v.partialMul[p] = p == 0 ? 1.0 : fadeMultiplier(seconds * 4.0 / p);
    }
    SDL_UnlockAudioDevice(deviceId);
}

// Spawns and updates light trails
void updateLightTrails(int keyId, int xPos, int width, bool isPressed, SDL_Color color) {
    bool growing = false;
    for (auto& trail : lightTrails) {
        if (trail.keyId == keyId && trail.isGrowing) {
            growing = true;
            trail.isGrowing = isPressed;
        }
    }
    if (isPressed && !growing)
        lightTrails.push_back({ keyId, (float)(xPos + 4), (float)PIANO_Y, (float)(width - 8), 0.0f, true, color });
}

// 8x8 Bitmapped Font Renderer
void drawCharBitmapped(SDL_Renderer* renderer, char c, int x, int y, int scale) {
    Uint8 rows[8] = {0};
    auto g = [&](int a, int b, int d, int e, int f, int h = 0) {
        rows[0]=a; rows[1]=b; rows[2]=d; rows[3]=e; rows[4]=f; rows[5]=h;
    };
    switch (c) {
        case 'A': g(0x18,0x3C,0x66,0x7E,0x66,0x66); break; case 'B': g(0x7C,0x66,0x7C,0x66,0x7C); break;
        case 'C': g(0x3C,0x66,0x60,0x66,0x3C); break; case 'D': g(0x78,0x6C,0x66,0x6C,0x78); break;
        case 'E': g(0x7E,0x60,0x7C,0x60,0x7E); break; case 'F': g(0x7E,0x60,0x7C,0x60,0x60); break;
        case 'G': g(0x3C,0x60,0x6E,0x66,0x3E); break; case 'H': g(0x66,0x66,0x7E,0x66,0x66); break;
        case 'I': g(0x3C,0x18,0x18,0x18,0x3C); break; case 'J': g(0x1E,0x0C,0x0C,0xCC,0x78); break;
        case 'K': g(0x66,0x6C,0x78,0x6C,0x66); break; case 'L': g(0x60,0x60,0x60,0x60,0x7E); break;
        case 'M': g(0x63,0x77,0x5B,0x6B,0x63); break; case 'N': g(0x66,0x76,0x5E,0x4E,0x66); break;
        case 'O': g(0x3C,0x66,0x66,0x66,0x3C); break; case 'P': g(0x7C,0x66,0x7C,0x60,0x60); break;
        case 'Q': g(0x3C,0x66,0x66,0x6C,0x36); break; case 'R': g(0x7C,0x66,0x7C,0x6C,0x66); break;
        case 'S': g(0x3C,0x60,0x3C,0x06,0x3C); break; case 'T': g(0x7E,0x18,0x18,0x18,0x18); break;
        case 'U': g(0x66,0x66,0x66,0x66,0x3C); break; case 'V': g(0x66,0x66,0x66,0x3C,0x18); break;
        case 'W': g(0x63,0x6B,0x5B,0x3E,0x36); break; case '#': g(0x24,0x7E,0x24,0x7E,0x24); break;
        case ':': g(0,0x18,0,0x18,0); break;
        case 'Y': rows[0]=0x66; rows[1]=0x66; rows[2]=0x3C; rows[3]=0x18; rows[4]=0x18; break;
        case '%': rows[0]=0x62; rows[1]=0x64; rows[2]=0x08; rows[3]=0x13; rows[4]=0x23; break;
        case '>': rows[0]=0x30; rows[1]=0x18; rows[2]=0x0C; rows[3]=0x18; rows[4]=0x30; break;
        case '0': g(0x3C,0x66,0x66,0x66,0x3C); break; case '1': g(0x18,0x38,0x18,0x18,0x3C); break;
        case '2': g(0x3C,0x06,0x3C,0x60,0x7E); break; case '3': g(0x3C,0x06,0x1C,0x06,0x3C); break;
        case '4': g(0x66,0x66,0x7E,0x06,0x06); break; case '5': g(0x7E,0x60,0x7C,0x06,0x7C); break;
        case '6': g(0x3C,0x60,0x7C,0x66,0x3C); break; case '7': g(0x7E,0x06,0x0C,0x18,0x18); break;
        case '8': g(0x3C,0x66,0x3C,0x66,0x3C); break; case '9': g(0x3C,0x66,0x3E,0x06,0x3C); break;
        default: break;
    }
    for (int r = 0; r < 8; ++r) {
        for (int col = 0; col < 8; ++col) {
            if (rows[r] & (1 << (7 - col))) {
                SDL_Rect pixel = { x + col * scale, y + r * scale, scale, scale };
                SDL_RenderFillRect(renderer, &pixel);
            }
        }
    }
}

void drawText(SDL_Renderer* renderer, const std::string& text, int x, int y, int scale = 3) {
    SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
    for (char c : text) {
        drawCharBitmapped(renderer, c, x, y, scale);
        x += 8 * scale;
    }
}

const int SETTING_COUNT = 6;

void changeSetting(int row, int dir) {
    SDL_LockAudioDevice(deviceId);
    Settings& s = settings;
    if (row == 0) s.wave = (s.wave + dir + WAVE_COUNT) % WAVE_COUNT;
    if (row == 1) s.volume = std::max(0, std::min(100, s.volume + dir * 5));
    if (row == 2) s.tone = std::max(0, std::min(100, s.tone + dir * 5));
    if (row == 3) s.attackMs = std::max(5, std::min(500, s.attackMs + dir * 5));
    if (row == 4) s.decayMs = std::max(250, std::min(10000, s.decayMs + dir * 250));
    if (row == 5) s.releaseMs = std::max(50, std::min(3000, s.releaseMs + dir * 50));
    SDL_UnlockAudioDevice(deviceId);
}

void drawSettings(SDL_Renderer* renderer, int selected) {
    SDL_Rect panel = { 180, 55, 540, 210 };
    SDL_SetRenderDrawColor(renderer, 35, 35, 50, 255);
    SDL_RenderFillRect(renderer, &panel);

    const std::string labels[SETTING_COUNT] = { "WAVE", "VOLUME", "TONE", "ATTACK", "DECAY", "RELEASE" };
    const std::string values[SETTING_COUNT] = {
        WAVE_NAMES[settings.wave],
        std::to_string(settings.volume) + "%", std::to_string(settings.tone) + "%",
        std::to_string(settings.attackMs) + " MS", std::to_string(settings.decayMs) + " MS",
        std::to_string(settings.releaseMs) + " MS" };

    for (int i = 0; i < SETTING_COUNT; ++i) {
        int y = 70 + i * 32;
        if (i == selected) drawText(renderer, ">", 200, y, 2);
        drawText(renderer, labels[i], 230, y, 2);
        drawText(renderer, values[i], 470, y, 2);
    }
}

int main(int argc, char* argv[]) {
    if (SDL_Init(SDL_INIT_AUDIO | SDL_INIT_VIDEO) < 0) {
        std::cerr << "SDL Init Failed: " << SDL_GetError() << std::endl;
        return 1;
    }
    SDL_Window* window = SDL_CreateWindow("SDL2 Tuned Piano Synthesizer", SDL_WINDOWPOS_CENTERED,
                                          SDL_WINDOWPOS_CENTERED, WINDOW_WIDTH, WINDOW_HEIGHT, SDL_WINDOW_SHOWN);
    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);

    SDL_AudioSpec desiredSpec;
    SDL_zero(desiredSpec);
    desiredSpec.freq = SAMPLE_RATE;
    desiredSpec.format = AUDIO_F32SYS;
    desiredSpec.channels = 1;
    desiredSpec.samples = 512;
    desiredSpec.callback = AudioSynthesizerCallback;

    SDL_AudioSpec obtainedSpec;
    buildWavetables();
    deviceId = SDL_OpenAudioDevice(nullptr, 0, &desiredSpec, &obtainedSpec, SDL_AUDIO_ALLOW_SAMPLES_CHANGE);
    if (deviceId == 0) std::cerr << "Audio failed: " << SDL_GetError() << std::endl;
    SDL_PauseAudioDevice(deviceId, 0);

    bool running = true;
    SDL_Event event;
    int startX = (WINDOW_WIDTH - (8 * KEY_WIDTH)) / 2;

    const SDL_Scancode middleRowKeys[8] = { SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D, SDL_SCANCODE_F,
                                            SDL_SCANCODE_G, SDL_SCANCODE_H, SDL_SCANCODE_J, SDL_SCANCODE_K };
    const SDL_Scancode lowerRowKeys[8]  = { SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_C, SDL_SCANCODE_V,
                                            SDL_SCANCODE_B, SDL_SCANCODE_N, SDL_SCANCODE_M, SDL_SCANCODE_COMMA };
    const SDL_Scancode topBlackKeys[5]  = { SDL_SCANCODE_W, SDL_SCANCODE_E, SDL_SCANCODE_T, SDL_SCANCODE_Y, SDL_SCANCODE_U };

    const int blackPositions[5] = { 0, 1, 3, 4, 5 };
    const int MINOR_OFFSETS[8] = { 0, 2, 3, 5, 7, 8, 10, 12 }; // C natural minor
    bool showSettings = false;
    int selected = 0;

    while (running) {
        int oct = currentOctave.load();
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) running = false;
            if (event.type != SDL_KEYDOWN && event.type != SDL_KEYUP) continue;

            SDL_Scancode key = event.key.keysym.scancode;
            bool down = event.type == SDL_KEYDOWN;

            if (down) {
                if (key == SDL_SCANCODE_ESCAPE) running = false;
                if (key == SDL_SCANCODE_TAB && !event.key.repeat) showSettings = !showSettings;
                if (showSettings) {
                    if (key == SDL_SCANCODE_UP) selected = (selected + SETTING_COUNT - 1) % SETTING_COUNT;
                    if (key == SDL_SCANCODE_DOWN) selected = (selected + 1) % SETTING_COUNT;
                    if (key == SDL_SCANCODE_LEFT) changeSetting(selected, -1);
                    if (key == SDL_SCANCODE_RIGHT) changeSetting(selected, 1);
                }
                if ((key == SDL_SCANCODE_RIGHTBRACKET || (!showSettings && key == SDL_SCANCODE_RIGHT)) && oct < 7) currentOctave = ++oct;
                if ((key == SDL_SCANCODE_LEFTBRACKET || (!showSettings && key == SDL_SCANCODE_LEFT)) && oct > 1) currentOctave = --oct;
            }
            if (event.key.repeat) continue;

            auto play = [&](int id, int semitone) {
                if (down) noteOn(id, getTunedFrequency(semitone, oct));
                else noteOff(id);
            };
            for (int i = 0; i < 8; ++i) {
                if (key == middleRowKeys[i]) play(i, WHITE_NOTE_OFFSETS[i]);
                if (key == lowerRowKeys[i]) play(i + 100, MINOR_OFFSETS[i]);
            }
            for (int i = 0; i < 5; ++i) {
                if (key == topBlackKeys[i]) play(i + 200, BLACK_NOTE_OFFSETS[i]);
            }
        }

        // Light trails and the note readout follow the keys currently held
        const Uint8* state = SDL_GetKeyboardState(NULL);
        activeNoteText = "NONE";
        for (int i = 0; i < 8; ++i) {
            int xPos = startX + (i * KEY_WIDTH);
            bool major = state[middleRowKeys[i]], minor = state[lowerRowKeys[i]];
            updateLightTrails(i, xPos, KEY_WIDTH, major, TRAIL_COLORS[i]);
            updateLightTrails(i + 100, xPos, KEY_WIDTH, minor, TRAIL_COLORS[i]);
            if (major) activeNoteText = NOTE_NAMES[WHITE_NOTE_OFFSETS[i]] + std::to_string(oct + i / 7);
            if (minor) activeNoteText = NOTE_NAMES[MINOR_OFFSETS[i]] + std::to_string(oct + i / 7) + " MIN";
        }
        for (int i = 0; i < 5; ++i) {
            int xPos = startX + (blackPositions[i] * KEY_WIDTH) + (int)(KEY_WIDTH * 0.65);
            bool isPressed = state[topBlackKeys[i]];
            updateLightTrails(i + 200, xPos, (int)(KEY_WIDTH * 0.6), isPressed, {255, 255, 255, 255});
            if (isPressed) activeNoteText = NOTE_NAMES[BLACK_NOTE_OFFSETS[i]] + std::to_string(oct);
        }

        // Update Floating Light Trails
        for (auto it = lightTrails.begin(); it != lightTrails.end();) {
            it->y -= 4.0f;
            if (it->isGrowing) it->height += 4.0f;
            if (it->y + it->height < 0) it = lightTrails.erase(it);
            else ++it;
        }

        SDL_SetRenderDrawColor(renderer, 15, 15, 20, 255);
        SDL_RenderClear(renderer);

        for (const auto& trail : lightTrails) {
            SDL_SetRenderDrawColor(renderer, trail.color.r, trail.color.g, trail.color.b, 255);
            SDL_Rect rect = {(int)trail.x, (int)trail.y, (int)trail.width, (int)trail.height};
            SDL_RenderFillRect(renderer, &rect);
        }

        drawText(renderer, "KEY: " + activeNoteText, 20, 20, 3);
        drawText(renderer, "OCTAVE: " + std::to_string(oct), WINDOW_WIDTH - 260, 20, 3);

        if (showSettings) drawSettings(renderer, selected);
        else drawText(renderer, "TAB: SETTINGS", 20, 60, 2);

        // Draw 8 White Keys
        for (int i = 0; i < 8; ++i) {
            if (state[middleRowKeys[i]] || state[lowerRowKeys[i]]) SDL_SetRenderDrawColor(renderer, 170, 210, 255, 255);
            else SDL_SetRenderDrawColor(renderer, 240, 240, 240, 255);
            SDL_Rect keyRect = { startX + (i * KEY_WIDTH), PIANO_Y, KEY_WIDTH - 3, PIANO_HEIGHT };
            SDL_RenderFillRect(renderer, &keyRect);
        }
        for (int i = 0; i < 5; ++i) {
            int x = startX + (blackPositions[i] * KEY_WIDTH) + (int)(KEY_WIDTH * 0.65);
            if (state[topBlackKeys[i]]) SDL_SetRenderDrawColor(renderer, 120, 160, 255, 255);
            else SDL_SetRenderDrawColor(renderer, 25, 25, 25, 255);
            SDL_Rect keyRect = { x, PIANO_Y, (int)(KEY_WIDTH * 0.6), 110 };
            SDL_RenderFillRect(renderer, &keyRect);
        }
        SDL_RenderPresent(renderer);
        SDL_Delay(10);
    }

    SDL_CloseAudioDevice(deviceId);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}