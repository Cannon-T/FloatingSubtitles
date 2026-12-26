#include "Manager.h"

#include <algorithm>
#include <string_view>

#include "Compatibility.h"
#include "ImGui/Util.h"
#include "RayCaster.h"
#include "SettingLoader.h"

namespace
{
	// [PATCH: pua-dragon-fallback / pua-dual-subtitle]
	// The Chinese localization encodes dragon language in the Unicode Private
	// Use Area (U+E027-U+E049), whose glyphs only exist in Scaleform's
	// Dragon_script SWF font. ImGui's TTF fonts have no glyphs there and render
	// every character as '?'. Detect PUA characters so the untouched original
	// can be shown on the fixed Scaleform subtitle while the floating copy is
	// stripped down to its localized translation.
	bool ContainsPrivateUseChars(const char* a_text)
	{
		if (!a_text) {
			return false;
		}

		const auto* p = reinterpret_cast<const unsigned char*>(a_text);
		while (*p) {
			if ((*p == 0xEE || *p == 0xEF) && p[1] && p[2] &&
				(p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
				const std::uint32_t cp = ((*p & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
				if (cp >= 0xE000 && cp <= 0xF8FF) {
					return true;
				}
			}
			++p;
		}
		return false;
	}

	// [PATCH: pua-dual-subtitle]
	// Build the ImGui-safe floating copy of a dragon-language subtitle. ANK-style
	// lines are "<dragon>！<br>（龙吼：translation）", so dropping the dragon run
	// up to the first <br> avoids leaving stray punctuation next to the Chinese
	// translation. For any other layout, strip PUA code points individually.
	std::string StripPrivateUseChars(const std::string& a_text)
	{
		std::size_t brEnd = std::string::npos;
		for (std::size_t i = 0; i + 2 < a_text.size(); ++i) {
			if (a_text[i] == '<' && (a_text[i + 1] == 'b' || a_text[i + 1] == 'B') &&
				(a_text[i + 2] == 'r' || a_text[i + 2] == 'R')) {
				if (const auto gt = a_text.find('>', i + 3); gt != std::string::npos) {
					brEnd = gt + 1;
					break;
				}
			}
		}
		if (brEnd != std::string::npos && ContainsPrivateUseChars(a_text.substr(0, brEnd).c_str())) {
			return a_text.substr(brEnd);
		}

		const std::string_view view(a_text);
		std::string           out;
		out.reserve(view.size());
		for (std::size_t i = 0; i < view.size();) {
			const auto  c = static_cast<unsigned char>(view[i]);
			std::size_t len = 1;
			if (c >= 0xF0) {
				len = 4;
			} else if (c >= 0xE0) {
				len = 3;
			} else if (c >= 0xC0) {
				len = 2;
			}
			len = std::min(len, view.size() - i);

			bool isPUA = false;
			if (len == 3 && (c == 0xEE || c == 0xEF)) {
				const std::uint32_t cp = ((c & 0x0F) << 12) |
					((static_cast<unsigned char>(view[i + 1]) & 0x3F) << 6) |
					(static_cast<unsigned char>(view[i + 2]) & 0x3F);
				isPUA = cp >= 0xE000 && cp <= 0xF8FF;
			}
			if (!isPUA) {
				out.append(view.substr(i, len));
			}
			i += len;
		}
		return out;
	}

	// [PATCH: onscreen-clamp]
	// Keep the whole wrapped subtitle block inside the viewport. Visibility is
	// tested against the speaker's body, but the anchor is the head node plus
	// fHeadOffset; near a close-up that anchor can project outside the screen
	// while the body still tests kVisible. In that case the old code drew the
	// text off-screen and skipped the offscreen fallback entirely -> nothing
	// was shown. Here the anchor is clamped by the real wrapped width/height,
	// so within the screen bounds this is a no-op and only off-screen anchors
	// get pulled back onto the edge.
	void ClampSubtitlePos(DualSubtitle::ScreenParams& a_params, const DualSubtitle& a_sub)
	{
		const ImVec2 displaySize = ImGui::GetIO().DisplaySize;
		if (displaySize.x <= 0.0f || displaySize.y <= 0.0f) {
			return;
		}

		const float lineHeight = ImGui::GetTextLineHeight();
		float       halfWidth = 0.0f;
		std::size_t primaryLines = 0;
		std::size_t secondaryLines = 0;

		for (const auto& line : a_sub.primary.lines) {
			halfWidth = std::max(halfWidth, line.sizeX * 0.5f);
			++primaryLines;
		}
		for (const auto& line : a_sub.secondary.lines) {
			halfWidth = std::max(halfWidth, line.sizeX * 0.5f);
			++secondaryLines;
		}
		if (!a_params.speakerName.empty()) {
			halfWidth = std::max(halfWidth, ImGui::CalcTextSize((a_params.speakerName + ":").c_str()).x * 0.5f);
		}

		const float padX = std::min(8.0f, displaySize.x * 0.02f);
		const float padY = std::min(8.0f, displaySize.y * 0.02f);

		// Text is drawn upward from posY. DrawSubtitle takes posY by reference,
		// so with dual subtitles the secondary block and the primary block stack
		// (secondary is additionally offset up by spacing); the speaker name
		// then adds one more line above them.
		float textHeight = static_cast<float>(primaryLines) * lineHeight;
		if (secondaryLines > 0) {
			textHeight += static_cast<float>(secondaryLines) * lineHeight + a_params.spacing * lineHeight;
		}
		if (!a_params.speakerName.empty()) {
			textHeight += lineHeight;
		}

		const auto clamped = [](float value, float low, float high) {
			return low <= high ? std::clamp(value, low, high) : (low + high) * 0.5f;
		};

		a_params.pos.x = clamped(a_params.pos.x, halfWidth + padX, displaySize.x - halfWidth - padX);
		a_params.pos.y = clamped(a_params.pos.y, textHeight + padY, displaySize.y - padY);
	}

	// [PATCH: cinematic-fallback]
	// Cinematic Conversation Camera (SceneDirector.dll) raises the global
	// "PhotoMode_IsActive" above 0.5 exactly while it films other people's
	// conversations, and lowers it afterwards. If Photo Mode isn't installed,
	// SceneDirector creates this global in memory (not in a plugin, not in the
	// save), so the lookup still works. When SceneDirector/Some other raiser
	// isn't present the global is missing, this returns false, and behaviour is
	// identical to the unpatched plugin.
	bool IsCinematicSceneActive()
	{
		static RE::TESGlobal* global = nullptr;
		// The camera mod publishes this global at data load. Keep retrying until
		// it shows up, so an early call here can't cache a permanent null.
		// Once found it's a cheap cached pointer for all later subtitle ticks.
		if (!global) {
			global = RE::TESForm::LookupByEditorID<RE::TESGlobal>("PhotoMode_IsActive"sv);
		}
		return global && global->value > 0.5f;
	}
}

std::pair<bool, bool> Manager::MCMSettings::LoadMCMSettings(const CSimpleIniA& a_ini)
{
	previous = current;

	// [PATCH: cinematic-fallback]
	current.cinematicFallback = a_ini.GetBoolValue("Settings", "bCinematicFallback", current.cinematicFallback);

	current.showGeneralSubtitles = a_ini.GetBoolValue("Settings", "bGeneralSubtitles", current.showGeneralSubtitles);
	current.showDialogueSubtitles = a_ini.GetBoolValue("Settings", "bDialogueSubtitles", current.showDialogueSubtitles);
	current.showDualSubs = a_ini.GetBoolValue("Settings", "bDualSubtitles", current.showDualSubs);

	showSpeakerName = a_ini.GetBoolValue("Settings", "bShowSpeakerName", showSpeakerName);

	subtitleHeadOffset = static_cast<float>(a_ini.GetDoubleValue("Settings", "fHeadOffset", 20.0)) * ModAPIHandler::GetSingleton()->GetResolutionScale();

	doRayCastChecks = a_ini.GetBoolValue("Settings", "bEnableRaycastChecks", doRayCastChecks);

	obscuredSubtitleAlpha = static_cast<float>(a_ini.GetDoubleValue("Settings", "fObscuredSubtitleOpacity", obscuredSubtitleAlpha));

	subtitleSpacing = static_cast<float>(a_ini.GetDoubleValue("Settings", "fDualSubtitleSpacing", subtitleSpacing));

	useBTPSWidgetPosition = a_ini.GetBoolValue("Settings", "bUseBTPSWidgetPosition", useBTPSWidgetPosition);
	useTrueHUDWidgetPosition = a_ini.GetBoolValue("Settings", "bUseTrueHUDWidgetPosition", useTrueHUDWidgetPosition);

	subtitleAlphaPrimary = static_cast<float>(a_ini.GetDoubleValue("Settings", "fSubtitleAlphaPrimary", subtitleAlphaPrimary));
	subtitleAlphaSecondary = static_cast<float>(a_ini.GetDoubleValue("Settings", "fSubtitleAlphaSecondary", subtitleAlphaSecondary));

	offscreenSubs = static_cast<OffscreenSubtitle>(a_ini.GetLongValue("Settings", "iOffscreenSubtitles", std::to_underlying(offscreenSubs)));
	maxOffscreenSubs = a_ini.GetLongValue("Settings", "iMaxOffscreenSubtitles", maxOffscreenSubs);

	return {
		previous.showDualSubs != current.showDualSubs, (!previous.showGeneralSubtitles && current.showGeneralSubtitles || !previous.showDialogueSubtitles && current.showDialogueSubtitles)
	};  // rebuild subs, hide subtitles
}

void Manager::LoadMCMSettings()
{
	SettingLoader::GetSingleton()->Load(FileType::kMCM, [this](auto& ini) {
		bool rebuildSubs = false;
		bool hideSubs = false;

		std::tie(rebuildSubs, hideSubs) = settings.LoadMCMSettings(ini);
		rebuildSubs |= localizedSubs.LoadMCMSettings(ini);

		// force hide vanilla subtitle
		if (hideSubs) {
			RE::SendHUDMenuMessage(RE::HUD_MESSAGE_TYPE::kHideSubtitle);
		}

		if (rebuildSubs) {
			RebuildProcessedSubtitles();
		}
	});

	localizedSubs.PostMCMSettingsLoad();
}

void Manager::OnDataLoaded()
{
	RE::UI::GetSingleton()->AddEventSink(this);

	localizedSubs.BuildLocalizedSubtitles();

	LoadMCMSettings();

	const auto gameMaxDistance = "fMaxSubtitleDistance:Interface"_ini.value();
	maxDistanceStartSq = gameMaxDistance * gameMaxDistance;
	maxDistanceEndSq = (gameMaxDistance * 1.05f) * (gameMaxDistance * 1.05f);

	REX::INFO("Max subtitle distance: {:.2f} (start), {:.2f} (end)", gameMaxDistance, gameMaxDistance * 1.05f);

	speakerColorU32 = "iSubtitleSpeakerNameColor:Interface"_ini.value();
	speakerColorFloat4 = ImGui::ColorConvertU32ToFloat4_RGB(speakerColorU32);

	REX::INFO("Subtitle speaker color: {},{},{} (0x{:X})", speakerColorFloat4.x, speakerColorFloat4.y, speakerColorFloat4.z, speakerColorU32);

	//RE::INIPrefSettingCollection::GetSingleton()->GetSetting("bGeneralSubtitles:Interface")->data.b = true;
	//RE::INIPrefSettingCollection::GetSingleton()->GetSetting("bDialogueSubtitles:Interface")->data.b = true;
}

bool Manager::SkipRender() const
{
	if (!visible) {
		return true;
	}

	const bool showGeneral = ShowGeneralSubtitles();
	const bool showDialogue = ShowDialogueSubtitles();

	return !showGeneral && !showDialogue;
}

void Manager::SetVisible(bool a_visible)
{
	visible = a_visible;
}

bool Manager::HandlesGeneralSubtitles() const
{
	return ShowGeneralSubtitles();
}

bool Manager::ShowGeneralSubtitles() const
{
	// [PATCH: cinematic-fallback] Hand general subtitles to the vanilla HUD
	// while a cinematic camera films an NPC conversation, so they stay at the
	// fixed bottom position instead of floating off a close-up frame.
	if (settings.current.cinematicFallback && IsCinematicSceneActive()) {
		return false;
	}
	return "bGeneralSubtitles:Interface"_pref.value() && settings.current.showGeneralSubtitles;
}

bool Manager::HandlesDialogueSubtitles() const
{
	return ShowDialogueSubtitles();
}

bool Manager::ShowDialogueSubtitles() const
{
	return "bDialogueSubtitles:Interface"_pref.value() && settings.current.showDialogueSubtitles && !ModAPIHandler::GetSingleton()->ACCInstalled();
}

DualSubtitle Manager::CreateDualSubtitles(const char* subtitle) const
{
	auto primarySub = localizedSubs.GetPrimarySubtitle(subtitle);
	if (settings.current.showDualSubs) {
		auto secondarySub = localizedSubs.GetSecondarySubtitle(subtitle);
		if (!primarySub.empty() && !secondarySub.empty() && primarySub != secondarySub) {
			return DualSubtitle(primarySub, secondarySub);
		}
	}
	return DualSubtitle(primarySub);
}

void Manager::AddProcessedSubtitle(const char* subtitle)
{
	WriteLocker locker(subtitleLock);
	processedSubtitles.try_emplace(subtitle, CreateDualSubtitles(subtitle));
}

const DualSubtitle& Manager::GetProcessedSubtitle(const RE::BSString& a_subtitle)
{
	{
		ReadLocker readLock(subtitleLock);
		if (auto it = processedSubtitles.find(a_subtitle.c_str()); it != processedSubtitles.end()) {
			return it->second;
		}
	}

	WriteLocker writeLock(subtitleLock);
	auto [it, inserted] = processedSubtitles.try_emplace(a_subtitle.c_str(), CreateDualSubtitles(a_subtitle.c_str()));
	return it->second;
}

void Manager::DrawProcessedSubtitle(const std::string& a_subtitle, DualSubtitle::ScreenParams a_params)
{
	{
		ReadLocker writeLock(subtitleLock);
		if (auto it = processedSubtitles.find(a_subtitle.c_str()); it != processedSubtitles.end()) {
			it->second.EnsureWrapped();
			ClampSubtitlePos(a_params, it->second);
			it->second.DrawDualSubtitle(a_params);
			return;
		}
	}

	WriteLocker writeLock(subtitleLock);
	auto [it, inserted] = processedSubtitles.try_emplace(a_subtitle.c_str(), CreateDualSubtitles(a_subtitle.c_str()));
	it->second.EnsureWrapped();
	ClampSubtitlePos(a_params, it->second);
	it->second.DrawDualSubtitle(a_params);
}

void Manager::AddSubtitle(RE::SubtitleManager* a_manager, const char* a_subtitle)
{
	if (!REX::STR::IS_EMPTY(a_subtitle) && !REX::STR::IS_ONLY_SPACE(a_subtitle)) {
		AddProcessedSubtitle(a_subtitle);

		RE::BSSpinLockGuard gameLocker(a_manager->lock);
		{
			auto& subtitleArray = reinterpret_cast<RE::BSTArray<RE::SubtitleInfoEx>&>(a_manager->subtitles);
			if (!subtitleArray.empty()) {
				auto& subInfo = subtitleArray.back();
				subInfo.flagsRaw() = 0;  // reset any junk values
				subInfo.alphaModifier() = std::bit_cast<std::uint32_t>(1.0f);
			}
		}
	}
}

void Manager::RebuildProcessedSubtitles()
{
	WriteLocker locker(subtitleLock);
	for (auto& [text, subs] : processedSubtitles) {
		subs = CreateDualSubtitles(text.c_str());
	}
}

void Manager::UpdateSubtitleInfo(RE::SubtitleInfoEx& a_subInfo, bool a_buildOffscreenSubs)
{
	a_subInfo.flagsRaw() = 0;

	const auto& ref = a_subInfo.speaker.get();

	if (a_subInfo.targetDistance == RE::NI_INFINITY) {
		auto refLoc = ref->GetWorldLocation();
		auto playerLoc = RE::PlayerCharacter::GetSingleton()->GetWorldLocation();
		a_subInfo.targetDistance = refLoc.GetSquaredDistance(playerLoc);
	}

	const bool showGeneral = ShowGeneralSubtitles();
	const bool showDialogue = ShowDialogueSubtitles();
	const bool isDialogueSpeaker = RE::MenuTopicManager::GetSingleton()->IsCurrentSpeaker(a_subInfo.speaker);

	if ((isDialogueSpeaker && !showDialogue) ||
		(!isDialogueSpeaker && !showGeneral) ||
		!a_subInfo.forceDisplay && a_subInfo.targetDistance > maxDistanceEndSq) {
		a_subInfo.setFlag(SubtitleFlag::kSkip, true);
		return;
	}

	// [PATCH: dialogue-speaker-name] The current conversation speaker stays in
	// the DialogueMenu text field (vanilla's fixed position) instead of floating.
	// Route it through BuildOffscreenSubtitle so the name can be prepended there;
	// the DialogueMenu hook suppresses vanilla's own line, so no duplicate.
	if (isDialogueSpeaker) {
		if (a_buildOffscreenSubs) {
			BuildOffscreenSubtitle(ref, a_subInfo.subtitle, true);
		}
		a_subInfo.setFlag(SubtitleFlag::kSkip, true);
		return;
	}

	// [PATCH: pua-dragon-fallback / pua-dual-subtitle] Dragon shout lines contain
	// PUA glyphs that only Scaleform's Dragon_script font can draw. Show the
	// untouched original on the fixed bottom subtitle (via offscreenSub) and
	// ALSO mark it for floating drawing; Draw() strips the PUA run so the
	// floating copy displays just the localized translation without '????'.
	if (ContainsPrivateUseChars(a_subInfo.subtitle.c_str())) {
		if (a_buildOffscreenSubs) {
			BuildOffscreenSubtitle(ref, a_subInfo.subtitle, false);
		}
		a_subInfo.setFlag(SubtitleFlag::kSkip, true);
		if (ref->IsActor()) {
			CalculateVisibility(a_subInfo);
			a_subInfo.setFlag(SubtitleFlag::kDraw,
				!a_subInfo.isFlagSet(SubtitleFlag::kObscured) || settings.obscuredSubtitleAlpha > 0.0f);
			CalculateAlphaModifier(a_subInfo);
		}
		return;
	}

	if (!ref->IsActor() || (ref->IsPlayerRef() && RE::PlayerCamera::GetSingleton()->IsInFirstPerson())) {
		if (a_buildOffscreenSubs) {
			BuildOffscreenSubtitle(ref, a_subInfo.subtitle, isDialogueSpeaker);
		}
		a_subInfo.setFlag(SubtitleFlag::kSkip, true);
		return;
	}

	CalculateVisibility(a_subInfo);

	if (a_subInfo.isFlagSet(SubtitleFlag::kOffscreen)) {
		if (a_buildOffscreenSubs) {
			BuildOffscreenSubtitle(ref, a_subInfo.subtitle, false);
		}
		return;
	}
	if (a_subInfo.isFlagSet(SubtitleFlag::kObscured)) {
		a_subInfo.setFlag(RE::SubtitleInfoEx::Flag::kDraw, settings.obscuredSubtitleAlpha > 0.0f);
	} else {
		a_subInfo.setFlag(SubtitleFlag::kDraw, true);
	}

	CalculateAlphaModifier(a_subInfo);
}

void Manager::CalculateAlphaModifier(RE::SubtitleInfoEx& a_subInfo) const
{
	if (!a_subInfo.isFlagSet(SubtitleFlag::kDraw)) {
		return;
	}

	const auto ref = a_subInfo.speaker.get();
	const auto actor = ref->As<RE::Actor>();

	float alpha = 1.0f;

	if (a_subInfo.isFlagSet(SubtitleFlag::kObscured)) {
		alpha *= settings.obscuredSubtitleAlpha;
	}

	if (a_subInfo.targetDistance > maxDistanceStartSq) {
		const float t = (a_subInfo.targetDistance - maxDistanceStartSq) / (maxDistanceEndSq - maxDistanceStartSq);

		constexpr auto cubicEaseOut = [](float t) -> float {
			return 1.0f - (t * t * t);
		};

		alpha *= cubicEaseOut(t);
	} else if (auto high = actor->GetHighProcess(); high && high->fadeAlpha < 1.0f) {
		alpha *= high->fadeAlpha;
	} else if (actor->IsDead() && actor->voiceTimer < 1.0f) {
		alpha *= actor->voiceTimer;
	}

	a_subInfo.alphaModifier() = std::bit_cast<std::uint32_t>(alpha);
}

std::string Manager::GetScaleformSubtitle(const RE::BSString& a_subtitle, bool a_dual)
{
	auto subtitle = GetProcessedSubtitle(a_subtitle).GetScaleformCompatibleSubtitle(a_dual);
	return subtitle.empty() ? a_subtitle.c_str() : subtitle;
}

void Manager::BuildOffscreenSubtitle(const RE::TESObjectREFRPtr& a_speaker, const RE::BSString& a_subtitle, bool a_dialogueSubtitle)
{
	if (!a_dialogueSubtitle && offscreenSubCount > settings.maxOffscreenSubs) {
		return;
	}

	bool dualSubs = settings.offscreenSubs == OffscreenSubtitle::kDual;

	auto scaleformSub = GetScaleformSubtitle(a_subtitle, dualSubs);
	if (a_dialogueSubtitle) {
		// [PATCH: dialogue-speaker-name] Prepend the speaker name to dialogue
		// subtitles using the same source/color as the floating and offscreen
		// ones. Obeys the existing bShowSpeakerName MCM switch.
		if (settings.showSpeakerName) {
			if (std::string name = ModAPIHandler::GetSingleton()->GetReferenceName(a_speaker); !name.empty()) {
				talkingActivatorSub = std::format("<font color='#{:06X}'>{}</font>: {}", speakerColorU32, name, scaleformSub);
			} else {
				talkingActivatorSub = scaleformSub;
			}
		} else {
			talkingActivatorSub = scaleformSub;
		}
	} else {
		if (std::string name = ModAPIHandler::GetSingleton()->GetReferenceName(a_speaker); !name.empty()) {
			offscreenSub.append(std::format("<font color='#{:06X}'>{}</font>: {}", speakerColorU32, name, scaleformSub));
		} else {
			offscreenSub.append(scaleformSub);
		}
		offscreenSub.append(dualSubs && scaleformSub.contains("\n") ? "\n\n" : "\n");
	}

	if (!a_dialogueSubtitle) {
		offscreenSubCount++;
	}
}

void Manager::QueueOffscreenSubtitle() const
{
	if (settings.offscreenSubs == OffscreenSubtitle::kDisabled && talkingActivatorSub.empty() && lastTalkingActivatorSub.empty()) {
		return;
	}

	if (lastTalkingActivatorSub != talkingActivatorSub) {
		SKSE::GetTaskInterface()->AddUITask([currentSub = talkingActivatorSub, prevSub = lastTalkingActivatorSub]() {
			if (auto dialogueMenu = RE::UI::GetSingleton()->GetMenu<RE::DialogueMenu>()) {
				if (!prevSub.empty()) {
					RE::FxResponseArgs<0> args{};
					RE::FxDelegate::Invoke(dialogueMenu->uiMovie.get(), "HideDialogueText", args);
				}
				if (!currentSub.empty()) {
					RE::FxResponseArgs<1> args{};
					args.Add(RE::GFxValue(currentSub));
					RE::FxDelegate::Invoke(dialogueMenu->uiMovie.get(), "ShowDialogueText", args);
				}
			}
		});
	} else if (lastOffscreenSub != offscreenSub) {
		SKSE::GetTaskInterface()->AddUITask([currentSub = offscreenSub, prevSub = lastOffscreenSub]() {
			if (auto hudMenu = RE::UI::GetSingleton()->GetMenu<RE::HUDMenu>()) {
				if (!prevSub.empty()) {
					RE::GFxValue subtitleText(prevSub);
					hudMenu->root.Invoke("HideSubtitle", nullptr, &subtitleText, 1);
				}
				if (!currentSub.empty()) {
					RE::GFxValue subtitleText(currentSub);
					hudMenu->root.Invoke("ShowSubtitle", nullptr, &subtitleText, 1);
				}
			}
		});
	}
}

RE::BSEventNotifyControl Manager::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	if (a_event && a_event->menuName == RE::DialogueMenu::MENU_NAME && !a_event->opening) {
		talkingActivatorSub.clear();
		lastTalkingActivatorSub.clear();
	}

	return RE::BSEventNotifyControl::kContinue;
}

void Manager::CalculateVisibility(RE::SubtitleInfoEx& a_subInfo)
{
	const auto ref = a_subInfo.speaker.get();
	const auto actor = ref->As<RE::Actor>();

	switch (RayCaster(actor).GetResult(false)) {
	case RayCaster::Result::kOffscreen:
		{
			a_subInfo.setFlag(RE::SubtitleInfoEx::Flag::kOffscreen, true);
			a_subInfo.setFlag(RE::SubtitleInfoEx::Flag::kObscured, false);
		}
		break;
	case RayCaster::Result::kObscured:
		{
			a_subInfo.setFlag(RE::SubtitleInfoEx::Flag::kObscured, true);
			a_subInfo.setFlag(RE::SubtitleInfoEx::Flag::kOffscreen, false);
		}
		break;
	case RayCaster::Result::kVisible:
		{
			a_subInfo.setFlag(RE::SubtitleInfoEx::Flag::kOffscreen, false);
			a_subInfo.setFlag(RE::SubtitleInfoEx::Flag::kObscured, false);
		}
		break;
	default:
		std::unreachable();
	}
}

void Manager::UpdateSubtitleInfo(RE::SubtitleManager* a_manager)
{
	if (SkipRender()) {
		return;
	}

	RE::BSSpinLockGuard gameLocker(a_manager->lock);
	{
		lastOffscreenSub = offscreenSub;
		offscreenSub.clear();
		offscreenSubCount = 0;
		lastTalkingActivatorSub = talkingActivatorSub;

		auto& subtitleArray = reinterpret_cast<RE::BSTArray<RE::SubtitleInfoEx>&>(a_manager->subtitles);

		for (auto& subInfo : subtitleArray) {
			if (const auto& ref = subInfo.speaker.get()) {
				UpdateSubtitleInfo(subInfo, true);
			}
		}

		QueueOffscreenSubtitle();
	}
}

RE::NiPoint3 Manager::GetSubtitleAnchorPosImpl(const RE::TESObjectREFRPtr& a_ref, float a_height)
{
	RE::NiPoint3 pos = a_ref->GetPosition();
	if (const auto headNode = RE::GetHeadNode(a_ref)) {
		pos = headNode->world.translate;
	} else {
		pos.z += a_height;
	}
	return pos;
}

RE::NiPoint3 Manager::CalculateSubtitleAnchorPos(const RE::SubtitleInfoEx& a_subInfo) const
{
	const auto ref = a_subInfo.speaker.get();
	const auto height = ref->GetHeight();

	auto pos = GetSubtitleAnchorPosImpl(ref, height);
	auto offset = settings.subtitleHeadOffset;

	if (auto overridePosZ = ModAPIHandler::GetSingleton()->GetWidgetPosZ(ref, settings.useBTPSWidgetPosition, settings.useTrueHUDWidgetPosition)) {
		pos.z = *overridePosZ;
		offset = settings.subtitleHeadOffset * 0.75f;
	}

	pos.z += offset * (height / 128.0f);

	return pos;
}

void Manager::Draw()
{
	if (SkipRender()) {
		return;
	}

	const auto subtitleManager = RE::SubtitleManager::GetSingleton();

	RE::BSSpinLockGuard gameLocker(subtitleManager->lock);
	{
		ImGui::SetNextWindowPos(ImGui::GetNativeViewportPos());
		ImGui::SetNextWindowSize(ImGui::GetNativeViewportSize());

		ImGui::Begin("##Main", nullptr, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBringToFrontOnFocus);
		{
			ImGui::GetWindowDrawList()->Flags |= ImDrawListFlags_TextNoPixelSnap;

			DualSubtitle::ScreenParams params;
			params.spacing = settings.subtitleSpacing;
			params.speakerColor = speakerColorFloat4;

			bool inFreeCameraMode = RE::PlayerCamera::GetSingleton()->IsInFreeCameraMode();

			auto& subtitleArray = reinterpret_cast<RE::BSTArray<RE::SubtitleInfoEx>&>(subtitleManager->subtitles);

			for (auto& subInfo : subtitleArray | std::views::reverse) {  // reverse order so closer subtitles get rendered on top
				if (const auto& ref = subInfo.speaker.get()) {
					if (inFreeCameraMode) {
						UpdateSubtitleInfo(subInfo, false);
					}

					if (!subInfo.isFlagSet(SubtitleFlag::kDraw)) {
						continue;
					}

					auto anchorPos = CalculateSubtitleAnchorPos(subInfo);
					auto zDepth = ImGui::WorldToScreenLoc(anchorPos, params.pos);
					if (zDepth < 0.0f) {
						continue;
					}

					auto alphaMult = std::bit_cast<float>(subInfo.alphaModifier());
					params.alphaPrimary = settings.subtitleAlphaPrimary * alphaMult;
					params.alphaSecondary = settings.subtitleAlphaSecondary * alphaMult;
					if (settings.showSpeakerName && !RE::IsCrosshairRef(ref)) {
						params.speakerName = ModAPIHandler::GetSingleton()->GetReferenceName(ref);
					} else {
						params.speakerName.clear();
					}

					std::string text = subInfo.subtitle.c_str();
					if (ContainsPrivateUseChars(text.c_str())) {
						// [PATCH: pua-dual-subtitle] The fixed bottom subtitle keeps
						// the original dragon glyphs; the floating copy gets only the
						// Chinese translation so ImGui never draws '????'.
						text = StripPrivateUseChars(text);
						if (text.empty()) {
							continue;
						}
					}
					DrawProcessedSubtitle(text, params);
				}
			}
		}
		ImGui::End();
	}
}
