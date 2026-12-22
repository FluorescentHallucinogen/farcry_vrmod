#include "StdAfx.h"
#include "VRHaptics.h"
#include "VRInput.h"
#include "VRManager.h"



void VRHaptics::Init(CXGame* game, VRInput* vrInput)
{
	m_pGame = game;
	m_vrInput = vrInput;
	CryLogAlways("Initialised haptics.");
	InitEffects();
}

float VRHaptics::EvaluateAmplitudeAtOffset(int hand, uint32_t stepOffset, bool& anyAlive) const
{
	anyAlive = false;
	float sum = 0.0f;
	const std::vector<ActiveHapticEffect>& active = m_activeEffects[hand];
	for (size_t i = 0; i < active.size(); ++i)
	{
		const uint32_t step = active[i].curStep + stepOffset;
		if (step < active[i].effect->numSteps)
		{
			anyAlive = true;
			sum += (active[i].effect->amplitudeSteps[step] / 255.0f) * active[i].amplitudeModifier;
		}
	}
	return clamp_tpl(sum * gVR->vr_haptics_effect_strength, 0.0f, 1.0f);
}

void VRHaptics::Update()
{
	const float stepDuration = 1.0f / HAPTIC_STEPS_PER_SEC;
	const float curTime = m_pGame->GetSystem()->GetITimer()->GetAsyncCurTime();

	for (int hand = 0; hand < 2; ++hand)
	{
		if (m_activeEffects[hand].empty())
		{
			if (m_sentAmplitude[hand] > 0.0f)
			{
				m_vrInput->TriggerHaptics(hand, 0.0f, 0.0f, 0.0f);
				m_sentAmplitude[hand] = 0.0f;
				m_sentEndTime[hand] = 0.0f;
			}
			m_dirty[hand] = false;
			continue;
		}

		// Guard against timer reset across level reloads / state changes.
		if (m_nextStepTime[hand] > curTime + 1.0f)
			m_nextStepTime[hand] = curTime + stepDuration;

		bool stepAdvanced = false;
		if (curTime >= m_nextStepTime[hand])
		{
			uint32_t stepsElapsed = 1 + (uint32_t)((curTime - m_nextStepTime[hand]) / stepDuration);
			if (stepsElapsed > MAX_HAPTIC_STEPS)
				stepsElapsed = MAX_HAPTIC_STEPS;
			m_nextStepTime[hand] += stepsElapsed * stepDuration;
			if (m_nextStepTime[hand] <= curTime)
				m_nextStepTime[hand] = curTime + stepDuration;

			for (std::vector<ActiveHapticEffect>::iterator it = m_activeEffects[hand].begin(); it != m_activeEffects[hand].end(); )
			{
				it->curStep += stepsElapsed;
				if (it->curStep >= it->effect->numSteps)
					it = m_activeEffects[hand].erase(it);
				else
					++it;
			}
			stepAdvanced = true;
		}

		if (m_activeEffects[hand].empty())
		{
			if (m_sentAmplitude[hand] > 0.0f)
			{
				m_vrInput->TriggerHaptics(hand, 0.0f, 0.0f, 0.0f);
				m_sentAmplitude[hand] = 0.0f;
				m_sentEndTime[hand] = 0.0f;
			}
			m_dirty[hand] = false;
			continue;
		}

		// Do not spam xrApplyHapticFeedback on intermediate 90 Hz / 120 Hz render frames:
		// re-issuing Bluetooth SimpleHapticsController commands every ~11 ms continually resets
		// ERM motors (such as HP Reverb G2 / WMR controllers) before they can spin up.
		if (!stepAdvanced && !m_dirty[hand] && m_sentAmplitude[hand] > 0.0f && curTime < m_sentEndTime[hand])
			continue;

		bool anyAlive = false;
		const float amplitude = EvaluateAmplitudeAtOffset(hand, 0, anyAlive);

		// Coalesce consecutive equal-amplitude steps so flat pulses play as one uninterrupted
		// vibration for their full duration while ramped envelopes still step smoothly at 30 Hz.
		float remainingInStep = m_nextStepTime[hand] - curTime;
		if (remainingInStep < 0.005f)
			remainingInStep = 0.005f;
		else if (remainingInStep > stepDuration)
			remainingInStep = stepDuration;

		uint32_t extraSteps = 0;
		for (uint32_t offset = 1; offset < MAX_HAPTIC_STEPS; ++offset)
		{
			bool nextAlive = false;
			const float nextAmp = EvaluateAmplitudeAtOffset(hand, offset, nextAlive);
			if (!nextAlive || fabsf(nextAmp - amplitude) > 0.004f)
				break;
			++extraSteps;
		}
		const float plateauDuration = remainingInStep + extraSteps * stepDuration;

		const bool amplitudeChanged = fabsf(amplitude - m_sentAmplitude[hand]) > 0.004f;
		const bool expiringSoon = (amplitude > 0.0f) && (curTime + 0.5f * stepDuration >= m_sentEndTime[hand]);

		if (amplitudeChanged || expiringSoon)
		{
			// Pass frequency = 0.0f (XR_FREQUENCY_UNSPECIFIED) rather than OpenVR's 30 Hz pulse rate
			// so OpenXR runtimes drive the actuator at its native resonant waveform.
			if (m_vrInput->TriggerHaptics(hand, amplitude, 0.0f, amplitude > 0.0f ? plateauDuration : 0.0f))
			{
				m_sentAmplitude[hand] = amplitude;
				m_sentEndTime[hand] = amplitude > 0.0f ? (curTime + plateauDuration) : 0.0f;
				m_dirty[hand] = false;
			}
		}
		else
		{
			m_dirty[hand] = false;
		}
	}
}

void VRHaptics::TriggerEffect(int hand, const char* effectName, float amplitudeModifier)
{
	if (hand < 0 || hand > 1)
		return;

	if (m_activeEffects[hand].size() >= 20)
	{
		// safety measure: limit amount of active effects
		return;
	}

	std::map<std::string, HapticEffect>::iterator it = m_effects.find(effectName);
	if (it == m_effects.end() || it->second.numSteps == 0)
		return;

	if (m_activeEffects[hand].empty())
	{
		const float curTime = m_pGame->GetSystem()->GetITimer()->GetAsyncCurTime();
		m_nextStepTime[hand] = curTime + (1.0f / HAPTIC_STEPS_PER_SEC);
	}

	m_activeEffects[hand].push_back(ActiveHapticEffect{ &it->second, 0, amplitudeModifier });
	m_dirty[hand] = true;
}

void VRHaptics::StopEffects(int hand)
{
	if (hand < 0 || hand > 1)
		return;

	m_activeEffects[hand].clear();
	m_dirty[hand] = false;
	m_sentAmplitude[hand] = 0.0f;
	m_sentEndTime[hand] = 0.0f;
	m_vrInput->TriggerHaptics(hand, 0.0f, 0.0f, 0.0f);
}

void VRHaptics::StopAllEffects()
{
	StopEffects(0);
	StopEffects(1);
}

void VRHaptics::CreateFlatEffect(const char* effectName, float duration, float amplitude, float easeInTime, float easeOutTime)
{
	HapticEffect& effect = m_effects[effectName];

	uint32_t numSteps = duration > 0.0f ? (uint32_t)(duration * HAPTIC_STEPS_PER_SEC + 0.5f) : 0;
	if (duration > 0.0f && amplitude > 0.0f && numSteps == 0)
		numSteps = 1;
	effect.numSteps = clamp_tpl<uint32_t>(numSteps, 0, MAX_HAPTIC_STEPS);
	for (uint32_t i = 0; i < effect.numSteps; ++i)
	{
		effect.amplitudeSteps[i] = 255 * amplitude;
	}

	uint32_t easeInSteps = clamp_tpl<uint32_t>(easeInTime * HAPTIC_STEPS_PER_SEC, 0, effect.numSteps);
	for (uint32_t i = 0; i < easeInSteps; ++i)
	{
		effect.amplitudeSteps[i] *= i * 1.0f / easeInSteps;
	}

	uint32_t easeOutSteps = clamp_tpl<uint32_t>(easeOutTime * HAPTIC_STEPS_PER_SEC, 0, effect.numSteps);
	for (uint32_t i = 0; i < easeOutSteps; ++i)
	{
		uint32_t idx = effect.numSteps - 1 - i;
		effect.amplitudeSteps[idx] *= i * 1.0f / easeOutSteps;
	}
}

void VRHaptics::CreateCustomEffect(const char* effectName, float* amplitudes, int count)
{
	HapticEffect& effect = m_effects[effectName];
	effect.numSteps = clamp_tpl<uint32_t>(count, 0, MAX_HAPTIC_STEPS);

	for (int i = 0; i < count; ++i)
	{
		effect.amplitudeSteps[i] = 255 * amplitudes[i];
	}
}

void VRHaptics::InitEffects()
{
}
