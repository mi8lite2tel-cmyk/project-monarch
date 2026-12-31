struct Out { float4 position : SV_Position; float2 place : TEXCOORD3; uint layer : SV_RenderTargetArrayIndex; };
Out main(uint n : SV_VertexID, uint i : SV_InstanceID) {
  Out o;
  o.place = float2(n & 1, n >> 1);
  o.position = float4(o.place, 0, 1);
  o.layer = i;
  return o;
}
