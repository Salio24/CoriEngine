struct PC {
	uint64_t dst;
	uint64_t payload;
	uint64_t indices;
	uint32_t unitsPerElement;
	uint32_t totalUnits;
	uint32_t stride;
	uint32_t pad;
};

[[vk::push_constant]]
PC pc;

// one 16 B unit per thread and iteration, unit u of the payload goes to element indices[u / unitsPerElement] of the destination,
// both pointers are 16 B aligned so the copy is one 128 bit load and store instead of four 32 bit ones under scalar layout
[shader("compute")]
[numthreads(64, 1, 1)]
void scatter16(uint3 threadID : SV_DispatchThreadID) {
	uint4* destination = (uint4*)pc.dst;
	uint4* payload = (uint4*)pc.payload;
	uint32_t* indices = (uint32_t*)pc.indices;

	for (uint32_t unit = threadID.x; unit < pc.totalUnits; unit += pc.stride) {
		uint32_t element = unit / pc.unitsPerElement;
		uint32_t part = unit - element * pc.unitsPerElement;
		storeAligned<16>(destination + (indices[element] * pc.unitsPerElement + part), loadAligned<16>(payload + unit));
	}
}

// the same with 4 B units, for elements whose size is not a multiple of 16 B
[shader("compute")]
[numthreads(64, 1, 1)]
void scatter4(uint3 threadID : SV_DispatchThreadID) {
	uint32_t* destination = (uint32_t*)pc.dst;
	uint32_t* payload = (uint32_t*)pc.payload;
	uint32_t* indices = (uint32_t*)pc.indices;

	for (uint32_t unit = threadID.x; unit < pc.totalUnits; unit += pc.stride) {
		uint32_t element = unit / pc.unitsPerElement;
		uint32_t part = unit - element * pc.unitsPerElement;
		destination[indices[element] * pc.unitsPerElement + part] = payload[unit];
	}
}
