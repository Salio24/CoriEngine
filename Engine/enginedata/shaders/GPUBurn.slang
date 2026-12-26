struct PC {
	uint64_t scratch;
	uint32_t iterations;
};

[[vk::push_constant]]
PC pc;

[shader("compute")]
[numthreads(64, 1, 1)]
void burn(uint3 threadID : SV_DispatchThreadID) {
	uint32_t* scratch = (uint32_t*)pc.scratch;

	uint32_t x = threadID.x * 747796405u + 2891336453u;

	for (uint32_t i = 0; i < pc.iterations; i++) {
		x = x * 1664525u + 1013904223u;
		x ^= x >> 13;
	}

	if (x == 0x12345678u) {
		scratch[threadID.x & 4095] = x;
	}
}
