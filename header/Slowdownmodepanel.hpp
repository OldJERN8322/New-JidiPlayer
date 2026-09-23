#pragma once
#include "imgui.h"
#include "midioutput.hpp"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <algorithm>

static constexpr int64_t kLagSimMin     =         512;
static constexpr int64_t kLagSimMax     = 134217728LL;
static constexpr int64_t kLagSimDefault =       65536;

extern int64_t s_lagSimEps;

static void FormatEps(char* buf, size_t bufsz, int64_t v)
{
    if (v == 0) { snprintf(buf, bufsz, "0"); return; }
    char tmp[32]; int pos = 0;
    int64_t n = v; int group = 0;
    while (n > 0) {
        if (group && group % 3 == 0) tmp[pos++] = ',';
        tmp[pos++] = '0' + (char)(n % 10);
        n /= 10; group++;
    }
    size_t w = 0;
    for (int i = pos - 1; i >= 0 && w + 1 < bufsz; --i)
        buf[w++] = tmp[i];
    buf[w] = '\0';
}

inline void DrawLagSimulatorPanel(MidiOutputEngine& engine)
{
    ImGui::PushStyleColor(ImGuiCol_Header,        ImVec4(0.22f, 0.12f, 0.32f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.32f, 0.18f, 0.46f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive,  ImVec4(0.42f, 0.22f, 0.58f, 1.00f));
    bool open = ImGui::CollapsingHeader("Slowdown mode");
    ImGui::PopStyleColor(3);
    if (!open) return;

    ImGui::Indent(8.0f);
    ImGui::Spacing();

    bool enabled = (engine.GetSimulateEventsPerSecond() > 0);
    if (ImGui::Checkbox("Enable slowdown mode", &enabled))
        engine.SetSimulateEventsPerSecond(enabled ? s_lagSimEps : 0);

    ImGui::SameLine();
    bool smooth = engine.GetLagSmoothRender();
    if (ImGui::Checkbox("Smooth Render", &smooth)) {
        engine.SetLagSmoothRender(smooth);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("When ON: visualizer scrolls smoothly while audio drifts late.\nWhen OFF: visualizer physically stutters with audio.");
    }

    if (!enabled) {
        ImGui::TextDisabled("(disabled - playback runs at full native speed)");
        ImGui::Unindent(8.0f);
        return;
    }

    ImGui::Spacing();
    static const int64_t kStep     =  1024;
    static const int64_t kStepFast = 65536; 
    ImGui::PushItemWidth(100.0f); 
    if (ImGui::InputScalar("##eps", ImGuiDataType_S64, &s_lagSimEps, &kStep, &kStepFast, "%lld")) {
        s_lagSimEps = std::clamp(s_lagSimEps, kLagSimMin, kLagSimMax);
        engine.SetSimulateEventsPerSecond(s_lagSimEps);
    }
    ImGui::PopItemWidth();

    ImGui::SameLine();
    ImGui::Text("Events / sec");

    char buf[32];
    FormatEps(buf, sizeof(buf), s_lagSimEps);
    ImGui::SameLine();
    ImGui::TextDisabled("(%s)", buf);

    struct Preset { const char* label; int64_t eps; const char* tip; };
    static constexpr Preset kPresets[] = {
		{ "Potato",   	512,         "Fishy usage." 						  						},
		{ "Lower",   	1024,        "Fishy less usage" 											},
		{ "Low",   		8192,        "Heavy lag, clear chord smear"           						},
		{ "Mid",   		32768,       "Noticeable on dense passages"           						},
		{ "Default",  	65536,       "Balanced starting point"                						},
		{ "Standard-",	131072,  	 "Different than Default preset x2"       						},
		{ "Standard",	262144,  	 "Non-skip event than 4096 Events Buffer size (Low latency)"    },
		{ "Standard+",  524288,      "Non-skip event than 8192 Events Buffer size (Low latency)"    },
		{ "Fast",  		1048576,     "Non-skip event than 16384 Events Buffer size (Low latency)"   },
		{ "Fast+",  	2097152,     "Non-skip event than 32768 Events Buffer size (Low latency)"   },
		{ "Faster",  	4194304,     "Non-skip event than 65536 Events Buffer size (Low latency)"   },
		{ "Faster+",  	8388608,     "Non-skip event than 131072 Events Buffer size (Low latency)"	},
		{ "Powerful-",  10485760LL,  "Powerful less than Faster preset x2.5"        				},
		{ "Powerful",  	16777216LL,  "Non-skip event than 262144 Events Buffer size (Low latency)"  },
		{ "Powerful+",  20971520LL,  "Powerful more than Faster preset x5"							},
		{ "Uncapped", 	134217728LL, "Effectively unlimited (2^27)"           						},
	};

    ImGui::TextDisabled("Presets:");
    ImGuiStyle& style = ImGui::GetStyle();
    float windowVisibleX2 = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;

    for (int i = 0; i < 16; ++i) {
        const auto& p = kPresets[i];
        bool isCurrent = (s_lagSimEps == p.eps);

        if (isCurrent) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.35f, 0.18f, 0.52f, 1.0f));
        if (ImGui::SmallButton(p.label)) {
            s_lagSimEps = p.eps;
            engine.SetSimulateEventsPerSecond(s_lagSimEps);
        }
        if (isCurrent) ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%lld EV/s", p.tip, (long long)p.eps);

        if (i < 15) {
            float lastButtonX2 = ImGui::GetItemRectMax().x;
            float nextButtonW  = ImGui::CalcTextSize(kPresets[i + 1].label).x + (style.FramePadding.x * 2.0f);
            float nextButtonX2 = lastButtonX2 + style.ItemSpacing.x + nextButtonW;

            if (nextButtonX2 < windowVisibleX2) {
                ImGui::SameLine();
            }
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    bool  lagging = engine.IsSimulateLagActive();
    float t       = (float)ImGui::GetTime();

    if (lagging) {
        float pulse = 0.5f + 0.5f * std::sin(t * 10.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.15f + 0.25f * pulse, 0.15f, 1.0f));
        ImGui::TextWrapped("EV/s LIMITED (SLOWDOWN ACTIVE)");
        ImGui::PopStyleColor();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 1.0f, 0.4f, 1.0f));
        ImGui::TextWrapped("OK");
        ImGui::PopStyleColor();
    }

    ImGui::PushStyleColor(ImGuiCol_PlotHistogram,
        lagging ? ImVec4(0.80f, 0.12f, 0.12f, 1.0f)
                : ImVec4(0.12f, 0.70f, 0.22f, 1.0f));
    ImGui::ProgressBar(lagging ? 0.0f : 1.0f, ImVec2(-1.0f, 5.0f), "");
    ImGui::PopStyleColor();

    ImGui::Unindent(8.0f);
}