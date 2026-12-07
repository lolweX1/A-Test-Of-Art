#include <SDL2/SDL.h>
#include <iostream>
#include <cmath>
#include <atomic>
#include <algorithm>
#include <vector>
#include <string>

const double M_PI_CONSTANT = 3.14159265358979323846;
const double TWO_PI = 2.0 * M_PI_CONSTANT;
const int SAMPLE_RATE = 48000;
const double AMPLITUDE = 0.15;

const int WINDOW_WIDTH = 900;
const int WINDOW_HEIGHT = 500;
const int PIANO_Y = 280;
const int PIANO_HEIGHT = 180;
const int KEY_WIDTH = 60;

// Low-Pass Filter State (1-pole LPF for felt hammer warmth)
double filterState = 0.0;
const double FILTER_CUTOFF = 0.20;

// Shared State
std::atomic<int> currentOctave(4); // Default Octave 4 (Middle C = C4)
std::string activeNoteText = "NONE";

struct Voice {
    bool active = false;
    bool keyHeld = false;
    double frequency = 0.0;
    double phase = 0.0;
    double envelope = 0.0;     // Volume envelope (1.0 = peak strike)
    double decayRate = 0.0;    // Rate at which held note loses energy
};

const int MAX_VOICES = 32; // Expanded voice pool to prevent voice stealing glitches
Voice voices[MAX_VOICES];

// 12-TET Note offsets from C (0 = C, 1 = C#, 2 = D...)
const int WHITE_NOTE_OFFSETS[8] = { 0, 2, 4, 5, 7, 9, 11, 12 }; // C, D, E, F, G, A, B, C
const int BLACK_NOTE_OFFSETS[5] = { 1, 3, 6, 8, 10 };           // C#, D#, F#, G#, A#
const std::string NOTE_NAMES[13] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B", "C" };

// Color palette for light trails
const SDL_Color TRAIL_COLORS[8] = {
    {230, 57, 70, 255},   // C
    {241, 153, 56, 255},  // D
    {254, 217, 91, 255},  // E
    {87, 204, 153, 255},  // F
    {72, 149, 239, 255},  // G
    {114, 9, 183, 255},   // A
    {247, 37, 133, 255},  // B
    {230, 57, 70, 255}    // C
};

struct LightTrail {
    int keyId;       // Unique ID for tracking hold/release state
    float x, y;
    float width, height;
    bool isGrowing;
    SDL_Color color;
};

std::vector<LightTrail> lightTrails;

// Calculate exact 12-TET frequency
double getTunedFrequency(int semitoneOffset, int octave) {
    int totalSemitonesFromC0 = (octave * 12) + semitoneOffset;
    int semitonesFromA4 = totalSemitonesFromC0 - 57; // A4 (440Hz) is 57 semitones from C0
    return 440.0 * std::pow(2.0, semitonesFromA4 / 12.0);
}

// Audio synthesizer callback
void AudioSynthesizerCallback(void* userdata, Uint8* stream, int len) {
    float* fStream = (float*)stream;
    int sampleLength = len / sizeof(float);

    const double releaseStep = 1.0 / (0.05 * SAMPLE_RATE); // 50ms rapid damper stop on release

    for (int i = 0; i < sampleLength; ++i) {
        float mixedSample = 0.0f;

        for (int v = 0; v < MAX_VOICES; ++v) {
            if (!voices[v].active) continue;

            // Blend Triangle + Sawtooth for rich piano string timbre
            float sawValue = (float)(1.0 - (voices[v].phase / M_PI_CONSTANT));
            float triangleValue = (float)(1.0 - 2.0 * std::abs((voices[v].phase / M_PI_CONSTANT) - 1.0));
            float tone = 0.6f * triangleValue + 0.4f * sawValue;

            mixedSample += (float)(tone * voices[v].envelope);

            // Advance phase
            voices[v].phase += TWO_PI * voices[v].frequency / SAMPLE_RATE;
            if (voices[v].phase >= TWO_PI) voices[v].phase = std::fmod(voices[v].phase, TWO_PI);

            // Real Piano Physics Decay
            if (voices[v].keyHeld) {
                voices[v].envelope -= voices[v].decayRate;
                if (voices[v].envelope <= 0.0) {
                    voices[v].envelope = 0.0;
                    voices[v].active = false;
                }
            } else {
                voices[v].envelope -= releaseStep;
                if (voices[v].envelope <= 0.0) {
                    voices[v].envelope = 0.0;
                    voices[v].active = false;
                }
            }
        }

        // Apply warmth filter
        filterState += FILTER_CUTOFF * (mixedSample - filterState);
        fStream[i] = (float)(AMPLITUDE * filterState);
    }
}

// Fixed voice triggering: prevents voice stealing while notes are actively decaying
void triggerVoice(double freq) {
    // 1. Check if voice with this frequency is already active and held
    for (int v = 0; v < MAX_VOICES; ++v) {
        if (voices[v].active && std::abs(voices[v].frequency - freq) < 0.1) {
            voices[v].keyHeld = true;
            return;
        }
    }
    // 2. Find an entirely inactive voice slot
    for (int v = 0; v < MAX_VOICES; ++v) {
        if (!voices[v].active) {
            voices[v].active = true;
            voices[v].keyHeld = true;
            voices[v].frequency = freq;
            voices[v].envelope = 1.0;

            double decaySeconds = 3.0 - (freq / 500.0);
            decaySeconds = std::max(1.0, decaySeconds);
            voices[v].decayRate = 1.0 / (decaySeconds * SAMPLE_RATE);
            return;
        }
    }
    // 3. Fallback: replace lowest envelope voice only if nearly silent
    int quietestIdx = -1;
    double lowestEnv = 0.05;
    for (int v = 0; v < MAX_VOICES; ++v) {
        if (!voices[v].keyHeld && voices[v].envelope < lowestEnv) {
            lowestEnv = voices[v].envelope;
            quietestIdx = v;
        }
    }
    if (quietestIdx != -1) {
        voices[quietestIdx].active = true;
        voices[quietestIdx].keyHeld = true;
        voices[quietestIdx].frequency = freq;
        voices[quietestIdx].envelope = 1.0;

        double decaySeconds = 3.0 - (freq / 500.0);
        decaySeconds = std::max(1.0, decaySeconds);
        voices[quietestIdx].decayRate = 1.0 / (decaySeconds * SAMPLE_RATE);
    }
}

// Spawns and updates light trails
void updateLightTrails(int keyId, int xPos, int width, bool isPressed, SDL_Color color) {
    if (isPressed) {
        bool foundGrowing = false;
        for (auto& trail : lightTrails) {
            if (trail.keyId == keyId && trail.isGrowing) {
                foundGrowing = true;
                break;
            }
        }
        if (!foundGrowing) {
            LightTrail trail;
            trail.keyId = keyId;
            trail.x = (float)(xPos + 4);
            trail.y = (float)PIANO_Y;
            trail.width = (float)(width - 8);
            trail.height = 0.0f;
            trail.isGrowing = true;
            trail.color = color;
            lightTrails.push_back(trail);
        }
    } else {
        for (auto& trail : lightTrails) {
            if (trail.keyId == keyId && trail.isGrowing) {
                trail.isGrowing = false;
            }
        }
    }
}

// 8x8 Bitmapped Font Renderer
void drawCharBitmapped(SDL_Renderer* renderer, char c, int x, int y, int scale) {
    uint8_t rows[8] = {0};
    switch (c) {
        case 'A': rows[0]=0x18; rows[1]=0x3C; rows[2]=0x66; rows[3]=0x7E; rows[4]=0x66; rows[5]=0x66; break;
        case 'B': rows[0]=0x7C; rows[1]=0x66; rows[2]=0x7C; rows[3]=0x66; rows[4]=0x7C; break;
        case 'C': rows[0]=0x3C; rows[1]=0x66; rows[2]=0x60; rows[3]=0x66; rows[4]=0x3C; break;
        case 'D': rows[0]=0x78; rows[1]=0x6C; rows[2]=0x66; rows[3]=0x6C; rows[4]=0x78; break;
        case 'E': rows[0]=0x7E; rows[1]=0x60; rows[2]=0x7C; rows[3]=0x60; rows[4]=0x7E; break;
        case 'F': rows[0]=0x7E; rows[1]=0x60; rows[2]=0x7C; rows[3]=0x60; rows[4]=0x60; break;
        case 'G': rows[0]=0x3C; rows[1]=0x60; rows[2]=0x6E; rows[3]=0x66; rows[4]=0x3E; break;
        case 'H': rows[0]=0x66; rows[1]=0x66; rows[2]=0x7E; rows[3]=0x66; rows[4]=0x66; break;
        case 'I': rows[0]=0x3C; rows[1]=0x18; rows[2]=0x18; rows[3]=0x18; rows[4]=0x3C; break;
        case 'J': rows[0]=0x1E; rows[1]=0x0C; rows[2]=0x0C; rows[3]=0xCC; rows[4]=0x78; break;
        case 'K': rows[0]=0x66; rows[1]=0x6C; rows[2]=0x78; rows[3]=0x6C; rows[4]=0x66; break;
        case 'L': rows[0]=0x60; rows[1]=0x60; rows[2]=0x60; rows[3]=0x60; rows[4]=0x7E; break;
        case 'M': rows[0]=0x63; rows[1]=0x77; rows[2]=0x5B; rows[3]=0x6B; rows[4]=0x63; break;
        case 'N': rows[0]=0x66; rows[1]=0x76; rows[2]=0x5E; rows[3]=0x4E; rows[4]=0x66; break;
        case 'O': rows[0]=0x3C; rows[1]=0x66; rows[2]=0x66; rows[3]=0x66; rows[4]=0x3C; break;
        case 'P': rows[0]=0x7C; rows[1]=0x66; rows[2]=0x7C; rows[3]=0x60; rows[4]=0x60; break;
        case 'R': rows[0]=0x7C; rows[1]=0x66; rows[2]=0x7C; rows[3]=0x6C; rows[4]=0x66; break;
        case 'S': rows[0]=0x3C; rows[1]=0x60; rows[2]=0x3C; rows[3]=0x06; rows[4]=0x3C; break;
        case 'T': rows[0]=0x7E; rows[1]=0x18; rows[2]=0x18; rows[3]=0x18; rows[4]=0x18; break;
        case 'U': rows[0]=0x66; rows[1]=0x66; rows[2]=0x66; rows[3]=0x66; rows[4]=0x3C; break;
        case 'V': rows[0]=0x66; rows[1]=0x66; rows[2]=0x66; rows[3]=0x3C; rows[4]=0x18; break;
        case 'W': rows[0]=0x63; rows[1]=0x6B; rows[2]=0x5B; rows[3]=0x3E; rows[4]=0x36; break;
        case '0': rows[0]=0x3C; rows[1]=0x66; rows[2]=0x66; rows[3]=0x66; rows[4]=0x3C; break;
        case '1': rows[0]=0x18; rows[1]=0x38; rows[2]=0x18; rows[3]=0x18; rows[4]=0x3C; break;
        case '2': rows[0]=0x3C; rows[1]=0x06; rows[2]=0x3C; rows[3]=0x60; rows[4]=0x7E; break;
        case '3': rows[0]=0x3C; rows[1]=0x06; rows[2]=0x1C; rows[3]=0x06; rows[4]=0x3C; break;
        case '4': rows[0]=0x66; rows[1]=0x66; rows[2]=0x7E; rows[3]=0x06; rows[4]=0x06; break;
        case '5': rows[0]=0x7E; rows[1]=0x60; rows[2]=0x7C; rows[3]=0x06; rows[4]=0x7C; break;
        case '6': rows[0]=0x3C; rows[1]=0x60; rows[2]=0x7C; rows[3]=0x66; rows[4]=0x3C; break;
        case '7': rows[0]=0x7E; rows[1]=0x06; rows[2]=0x0C; rows[3]=0x18; rows[4]=0x18; break;
        case '8': rows[0]=0x3C; rows[1]=0x66; rows[2]=0x3C; rows[3]=0x66; rows[4]=0x3C; break;
        case '9': rows[0]=0x3C; rows[1]=0x66; rows[2]=0x3E; rows[3]=0x06; rows[4]=0x3C; break;
        case '#': rows[0]=0x24; rows[1]=0x7E; rows[2]=0x24; rows[3]=0x7E; rows[4]=0x24; break;
        case ':': rows[1]=0x18; rows[3]=0x18; break;
        default: break;
    }

    for (int r = 0; r < 8; ++r) {
        uint8_t bits = rows[r];
        for (int col = 0; col < 8; ++col) {
            if (bits & (1 << (7 - col))) {
                SDL_Rect pixel = { x + col * scale, y + r * scale, scale, scale };
                SDL_RenderFillRect(renderer, &pixel);
            }
        }
    }
}

void drawText(SDL_Renderer* renderer, const std::string& text, int x, int y, int scale = 3) {
    SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
    int currentX = x;
    for (char c : text) {
        drawCharBitmapped(renderer, c, currentX, y, scale);
        currentX += 8 * scale;
    }
}

int main(int argc, char* argv[]) {
    if (SDL_Init(SDL_INIT_AUDIO | SDL_INIT_VIDEO) < 0) {
        std::cerr << "SDL Init Failed: " << SDL_GetError() << std::endl;
        return 1;
    }

    SDL_Window* window = SDL_CreateWindow("SDL2 Tuned Piano Synthesizer",
                                          SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                          WINDOW_WIDTH, WINDOW_HEIGHT, SDL_WINDOW_SHOWN);
    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);

    SDL_AudioSpec desiredSpec;
    SDL_zero(desiredSpec);
    desiredSpec.freq = SAMPLE_RATE;
    desiredSpec.format = AUDIO_F32;
    desiredSpec.channels = 1;
    desiredSpec.samples = 256;
    desiredSpec.callback = AudioSynthesizerCallback;

    SDL_AudioSpec obtainedSpec;
    SDL_AudioDeviceID deviceId = SDL_OpenAudioDevice(nullptr, 0, &desiredSpec, &obtainedSpec, SDL_AUDIO_ALLOW_SAMPLES_CHANGE);
    SDL_PauseAudioDevice(deviceId, 0);

    bool running = true;
    SDL_Event event;

    int startX = (WINDOW_WIDTH - (8 * KEY_WIDTH)) / 2;

    const SDL_Scancode middleRowKeys[8] = { SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D, SDL_SCANCODE_F,
                                            SDL_SCANCODE_G, SDL_SCANCODE_H, SDL_SCANCODE_J, SDL_SCANCODE_K };

    const SDL_Scancode lowerRowKeys[8]  = { SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_C, SDL_SCANCODE_V,
                                            SDL_SCANCODE_B, SDL_SCANCODE_N, SDL_SCANCODE_M, SDL_SCANCODE_COMMA };

    const SDL_Scancode topBlackKeys[5]  = { SDL_SCANCODE_W, SDL_SCANCODE_E, SDL_SCANCODE_T, SDL_SCANCODE_Y, SDL_SCANCODE_U };

    bool prevOctUp = false;
    bool prevOctDown = false;

    while (running) {
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) running = false;
        }

        const Uint8* state = SDL_GetKeyboardState(NULL);
        if (state[SDL_SCANCODE_ESCAPE]) running = false;

        // Octave switching (Right Arrow / ] = Up, Left Arrow / [ = Down)
        if ((state[SDL_SCANCODE_RIGHT] || state[SDL_SCANCODE_RIGHTBRACKET]) && !prevOctUp) {
            if (currentOctave < 7) currentOctave++;
        }
        if ((state[SDL_SCANCODE_LEFT] || state[SDL_SCANCODE_LEFTBRACKET]) && !prevOctDown) {
            if (currentOctave > 1) currentOctave--;
        }
        prevOctUp = state[SDL_SCANCODE_RIGHT] || state[SDL_SCANCODE_RIGHTBRACKET];
        prevOctDown = state[SDL_SCANCODE_LEFT] || state[SDL_SCANCODE_LEFTBRACKET];

        for (int v = 0; v < MAX_VOICES; ++v) voices[v].keyHeld = false;

        activeNoteText = "NONE";
        int oct = currentOctave.load();

        // 1. Middle Row (Major / Natural Scale)
        for (int i = 0; i < 8; ++i) {
            bool isPressed = state[middleRowKeys[i]];
            int xPos = startX + (i * KEY_WIDTH);
            updateLightTrails(i, xPos, KEY_WIDTH, isPressed, TRAIL_COLORS[i]);

            if (isPressed) {
                int semitone = WHITE_NOTE_OFFSETS[i];
                activeNoteText = NOTE_NAMES[semitone] + std::to_string(oct);
                triggerVoice(getTunedFrequency(semitone, oct));
            }
        }

        // 2. Lower Row (Minor Scale Transposition)
        for (int i = 0; i < 8; ++i) {
            bool isPressed = state[lowerRowKeys[i]];
            int xPos = startX + (i * KEY_WIDTH);
            updateLightTrails(i + 100, xPos, KEY_WIDTH, isPressed, TRAIL_COLORS[i]);

            if (isPressed) {
                int semitone = WHITE_NOTE_OFFSETS[i] - 1;
                if (semitone < 0) semitone = 0;
                activeNoteText = NOTE_NAMES[semitone] + std::to_string(oct) + " MIN";
                triggerVoice(getTunedFrequency(semitone, oct));
            }
        }

        // 3. Top Row (Black Keys / Sharps)
        int blackPositions[5] = { 0, 1, 3, 4, 5 };
        for (int i = 0; i < 5; ++i) {
            bool isPressed = state[topBlackKeys[i]];
            int pos = blackPositions[i];
            int xPos = startX + (pos * KEY_WIDTH) + (int)(KEY_WIDTH * 0.65);
            int width = (int)(KEY_WIDTH * 0.6);
            updateLightTrails(i + 200, xPos, width, isPressed, {255, 255, 255, 255});

            if (isPressed) {
                int semitone = BLACK_NOTE_OFFSETS[i];
                activeNoteText = NOTE_NAMES[semitone] + std::to_string(oct);
                triggerVoice(getTunedFrequency(semitone, oct));
            }
        }

        // Update Floating Light Trails
        for (auto it = lightTrails.begin(); it != lightTrails.end();) {
            if (it->isGrowing) {
                it->y -= 4.0f;
                it->height += 4.0f;
            } else {
                it->y -= 4.0f; // Float upward after key release
            }

            if (it->y + it->height < 0) {
                it = lightTrails.erase(it);
            } else {
                ++it;
            }
        }

        // Render Frame
        SDL_SetRenderDrawColor(renderer, 15, 15, 20, 255);
        SDL_RenderClear(renderer);

        // Draw Waterfall Light Trails
        for (const auto& trail : lightTrails) {
            SDL_SetRenderDrawColor(renderer, trail.color.r, trail.color.g, trail.color.b, 200);
            SDL_Rect rect = {(int)trail.x, (int)trail.y, (int)trail.width, (int)trail.height};
            SDL_RenderFillRect(renderer, &rect);
        }

        // Draw HUD Text
        drawText(renderer, "KEY: " + activeNoteText, 20, 20, 3);
        drawText(renderer, "OCTAVE: " + std::to_string(oct), WINDOW_WIDTH - 260, 20, 3);

        // Draw 8 White Keys
        for (int i = 0; i < 8; ++i) {
            bool isActive = state[middleRowKeys[i]] || state[lowerRowKeys[i]];
            if (isActive) {
                SDL_SetRenderDrawColor(renderer, 170, 210, 255, 255);
            } else {
                SDL_SetRenderDrawColor(renderer, 240, 240, 240, 255);
            }
            SDL_Rect keyRect = { startX + (i * KEY_WIDTH), PIANO_Y, KEY_WIDTH - 3, PIANO_HEIGHT };
            SDL_RenderFillRect(renderer, &keyRect);
        }

        // Draw 5 Black Keys
        for (int i = 0; i < 5; ++i) {
            int pos = blackPositions[i];
            int x = startX + (pos * KEY_WIDTH) + (int)(KEY_WIDTH * 0.65);
            bool isActive = state[topBlackKeys[i]];
            if (isActive) {
                SDL_SetRenderDrawColor(renderer, 120, 160, 255, 255); // Clearly highlighted blue when pressed
            } else {
                SDL_SetRenderDrawColor(renderer, 25, 25, 25, 255);
            }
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