#pragma once
// Logica de alineacion, sin dependencias del juego (se prueba en test/).
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <vector>

namespace spalign {

// Estado del jugador al empezar un tick de fisica.
struct Sample {
	float x, y, speed;
};

struct SpeedPortal {
	float left, right, speed;
};

struct Hit {
	size_t index;
	float x, speed;
};

constexpr float TICKS_PER_SECOND = 240.f;
constexpr float PLAYER_HALF_WIDTH = 15.f;

// Unidades por tick para cada valor de PlayerObject::m_playerSpeed.
inline float stepFor(float speed) {
	float perSecond = 311.58f;            // 1x (0.9)
	if (speed < 0.8f) perSecond = 251.16f; // 0.5x (0.7)
	else if (speed > 1.45f) perSecond = 576.f; // 4x (1.6)
	else if (speed > 1.2f) perSecond = 468.f;  // 3x (1.3)
	else if (speed > 1.0f) perSecond = 387.42f; // 2x (1.1)
	return perSecond / TICKS_PER_SECOND;
}

// Posicion de tick mas cercana a (x, y), o nada si el recorrido no pasa por ahi.
// Si el recorrido pasa varias veces por la misma X se elige la pasada mas cercana en Y.
inline std::optional<Hit> nearest(std::vector<Sample> const& path, float x, float y) {
	constexpr float WINDOW = 2.5f; // algo mas que el paso de 4x (2.4)
	constexpr float SAME_PASS_Y = 20.f;

	float bestDy = -1.f;
	for (auto const& s : path) {
		if (std::fabs(s.x - x) > WINDOW) continue;
		float dy = std::fabs(s.y - y);
		if (bestDy < 0.f || dy < bestDy) bestDy = dy;
	}
	if (bestDy < 0.f) return std::nullopt;

	std::optional<Hit> best;
	float bestDx = 0.f;
	for (size_t i = 0; i < path.size(); i++) {
		auto const& s = path[i];
		float dx = std::fabs(s.x - x);
		if (dx > WINDOW || std::fabs(s.y - y) > bestDy + SAME_PASS_Y) continue;
		if (!best || dx < bestDx) {
			best = Hit { i, s.x, s.speed };
			bestDx = dx;
		}
	}
	// Al final de una grabacion solo hay ticks a un lado: ahi no se puede redondear.
	if (best && bestDx > stepFor(best->speed) * 0.5f + 0.05f) return std::nullopt;
	return best;
}

// Recorrido teorico desde X=0. Supone que se tocan todos los portales de velocidad
// y no conoce cube snapping, teletransportes ni juego inverso.
inline std::vector<Sample> estimate(std::vector<SpeedPortal> portals, float startSpeed, float endX) {
	std::stable_sort(portals.begin(), portals.end(), [](auto const& a, auto const& b) {
		return a.left < b.left;
	});
	std::vector<Sample> path;
	float x = 0.f, speed = startSpeed;
	size_t next = 0;
	while (x <= endX) {
		path.push_back({ x, 0.f, speed });
		x += stepFor(speed);
		while (next < portals.size() && portals[next].left <= x + PLAYER_HALF_WIDTH) {
			if (portals[next].right >= x - PLAYER_HALF_WIDTH) speed = portals[next].speed;
			next++;
		}
	}
	return path;
}

}
