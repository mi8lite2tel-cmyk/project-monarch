// Reads and writes pixels the way Unreal Engine does: the types say 32-bit numbers,
// the image and the buffer behind them hold 8-bit ones.
[[vk::binding(0)]] Buffer<float4> source;
[[vk::binding(1)]] RWTexture2D<float4> target;
[[vk::binding(2)]] RWTexture2D<float> depth;
[numthreads(1, 1, 1)] void main(uint3 at : SV_DispatchThreadID) {
  float4 v = source[at.y * 16 + at.x];
  target[at.xy] = v * 0.5 + 0.5;
  depth[at.xy] = v.x;
}
