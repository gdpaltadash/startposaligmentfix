#include "../src/align.hpp"
#include <cstdio>
using namespace spalign;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FALLA linea %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main() {
	auto near_ = [](float a, float b, float e) { return std::fabs(a - b) <= e; };

	// Velocidad constante: los ticks son multiplos del paso.
	auto p = estimate({}, 0.9f, 3000.f);
	CHECK(p[0].x == 0.f);
	CHECK(near_(p[1000].x, 1298.25f, 0.05f));

	// La correccion nunca supera medio paso, y corregir dos veces no mueve nada.
	for (float sp : { 0.7f, 0.9f, 1.1f, 1.3f, 1.6f }) {
		auto path = estimate({}, sp, 5000.f);
		for (float x = 10.f; x < 4900.f; x += 7.37f) {
			auto h = nearest(path, x, 0.f);
			CHECK(h.has_value());
			if (!h) continue;
			CHECK(std::fabs(h->x - x) <= stepFor(sp) * 0.5f + 0.06f);
			auto again = nearest(path, h->x, 0.f);
			CHECK(again && again->x == h->x);
		}
	}

	// Empezar en el punto corregido reproduce los mismos ticks que desde 0.
	auto h = nearest(p, 1234.5f, 0.f);
	float x = h->x;
	for (size_t k = 0; k < 500; k++) { CHECK(near_(x, p[h->index + k].x, 0.01f)); x += stepFor(0.9f); }

	// El portal cambia el paso desde el tick siguiente al contacto.
	auto q = estimate({ { 500.f, 530.f, 1.3f } }, 0.9f, 1000.f);
	for (size_t i = 1; i < q.size(); i++) {
		bool touched = q[i - 1].x + PLAYER_HALF_WIDTH >= 500.f;
		CHECK(near_(q[i].x - q[i - 1].x, stepFor(touched ? 1.3f : 0.9f), 0.001f));
	}

	// Fuera de lo grabado no hay resultado.
	CHECK(!nearest(p, 9000.f, 0.f));
	CHECK(!nearest(p, p.back().x + 1.2f, 0.f));
	CHECK(!nearest({}, 0.f, 0.f));

	// Dos pasadas por la misma X: manda la mas cercana en Y.
	std::vector<Sample> two { { 100.f, 100.f, .9f }, { 101.3f, 100.f, .9f }, { 100.6f, 400.f, .9f } };
	CHECK(nearest(two, 100.6f, 390.f)->index == 2);
	CHECK(nearest(two, 100.4f, 110.f)->index == 0);

	std::printf(fails ? "%d fallos\n" : "Todo correcto\n", fails);
	return fails != 0;
}
