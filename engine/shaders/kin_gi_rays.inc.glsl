// Trace and update must agree on the direction of every answer. Offset each
// stored probe's azimuth by a golden-angle step before the batch rotation.
// Wrapping the product in uint preserves the fractional turn at large indices.
vec3 kin_gi_fibonacci(uint i, uint n, uint index) {
    const float phase = float(index * 2654435769u) * (6.28318530718 / 4294967296.0);
    const float phi = 2.399963229728653 * float(i) + phase;
    const float z = 1.0 - (2.0 * float(i) + 1.0) / float(n);
    const float r = sqrt(max(0.0, 1.0 - z * z));
    return vec3(cos(phi) * r, sin(phi) * r, z);
}
