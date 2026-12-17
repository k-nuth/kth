// Metal entry point of kernel_slhdsa.h, appended to it at build time
// (gpu/embed.cmake) when the signatures of two schemes are built.
// Verdicts of n SLH-DSA-SHA2-128s signatures: record i is SLH_RECORD_WORDS
// words from records + i * SLH_RECORD_WORDS.
kernel void slhdsa128s_kernel(device const u32* records [[buffer(0)]],
                              device uchar* out [[buffer(1)]],
                              constant u32& n [[buffer(2)]],
                              uint i [[thread_position_in_grid]]) {
    if (i >= n) return;
    out[i] = (uchar)gpu_slhdsa128s_verify_one(records + i * SLH_RECORD_WORDS);
}
