#pragma once
#include <cstdint>
#include <vector>

namespace WaveRevives {
template<class T> struct Batch {
	std::vector<T> slots;
	std::size_t next = 0;
	std::int64_t startUs;

	Batch(std::int64_t now, std::vector<T> (&sides)[2], unsigned first) : startUs(now) {
		slots.reserve(sides[0].size() + sides[1].size());
		for (std::size_t i = 0; i < sides[0].size() || i < sides[1].size(); ++i) {
			for (unsigned side : {first, first ^ 1u}) {
				if (i < sides[side].size()) slots.push_back(sides[side][i]);
			}
		}
		sides[0].clear();
		sides[1].clear();
	}
	std::size_t Due(std::int64_t now) const {
		if (now < startUs || slots.empty()) return 0;
		const auto elapsed = now - startUs;
		return elapsed >= 1'000'000 ? slots.size() : 1 + elapsed * slots.size() / 1'000'000;
	}
	// Allow even a 30 Hz server to keep up, but don't replay a whole stalled wave.
	std::size_t Budget() const { return (slots.size() + 29) / 30; }
};
}
