#include "mobridge_ring.hpp"

#include <cassert>
#include <cstdint>
#include <vector>

int main() {
    mobridge::bridge::SpscAudioRing<1024> ring;
    std::vector<uint8_t> in(600);
    for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<uint8_t>(i & 0xFF);

    // First write/read without wrap
    assert(ring.write(in.data(), in.size()) == 600);
    std::vector<uint8_t> out(600);
    assert(ring.read(out.data(), out.size()) == 600);
    assert(out == in);

    // Second write wraps across ring boundary
    assert(ring.write(in.data(), in.size()) == 600);
    assert(ring.read(out.data(), out.size()) == 600);
    assert(out == in);

    // Underrun fills remainder with silence and increments counter
    std::vector<uint8_t> silent(64, 0xAB);
    assert(ring.read(silent.data(), silent.size()) == 0);
    assert(ring.underruns.load() == 1);
    for (uint8_t b : silent) assert(b == 0);
    return 0;
}
