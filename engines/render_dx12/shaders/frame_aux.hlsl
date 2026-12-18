Texture2D<float4> source : register(t0);
StructuredBuffer<float> aux : register(t1);
RWByteAddressBuffer output : register(u0);
cbuffer Layout : register(b0) { uint width; uint height; uint pitch; uint pixelFormat; };
groupshared float luminances[64];
groupshared float3 sums[64];
groupshared float correction;
static const float strength = 2;
float axis(uint p) {
    uint i = p < 4 ? p : 7-p;
    float magnitude = i == 0 ? 1 : i == 1 ? .8477590650 : i == 2 ? .5664544974 : .1989123674;
    return p >= 4 ? -magnitude : magnitude;
}
[numthreads(8,8,1)]
void CS(uint3 pixel : SV_DispatchThreadID, uint3 group : SV_GroupID,
        uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 p = min(pixel.xy, uint2(width-1,height-1));
    float4 original = source.Load(int3(p,0));
    // Quantize the analysis to the eight-bit capture domain. The write below
    // retains the original ten-bit values, including every untouched low bit.
    float3 codes = floor(original.rgb * 255 + .5);
    float gray = dot(codes,float3(.2126,.7152,.0722));
    float basis = axis(local.x);
    luminances[index] = gray;
    GroupMemoryBarrierWithGroupSync();
    float neighbor = (luminances[local.y*8 + max(int(local.x)-1,0)]
        + luminances[local.y*8 + min(local.x+1,7)]
        + luminances[max(int(local.y)-1,0)*8 + local.x]
        + luminances[min(local.y+1,7)*8 + local.x]) * .25;
    bool invalid = pixel.x >= width || pixel.y >= height ||
        min(codes.r,min(codes.g,codes.b)) < 2 || max(codes.r,max(codes.g,codes.b)) > 253;
    // Eight-bit rounding can map a ten-bit value of 7 to code 2. Require
    // enough native headroom for both steps so clipping never loses low bits.
    if (pixelFormat == 2) invalid = invalid ||
        min(original.r,min(original.g,original.b))*1023 < 8 ||
        max(original.r,max(original.g,original.b))*1023 > 1015;
    sums[index] = float3(gray*basis,abs(gray-neighbor),invalid ? 1 : 0);
    GroupMemoryBarrierWithGroupSync();
    for (uint stride=32; stride>0; stride>>=1) {
        if (index < stride) sums[index] += sums[index+stride];
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0) {
        float bit = aux[(group.y%46)*46 + group.x%46] > 0 ? 1 : 0;
        float projection = sums[0].x / 41.8100148760;
        float target = (floor((projection/strength-bit)*.5+.5)*2+bit)*strength;
        correction = sums[0].y >= 64 && sums[0].z == 0 ? target-projection : 0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (pixel.x < width && pixel.y < height) {
        float threshold = aux[2116+index];
        float magnitude = (abs(correction) > threshold ? 1 : 0)
            + (abs(correction) > 1+threshold ? 1 : 0);
        float change = magnitude*sign(correction)*sign(basis);
        uint packed;
        if (pixelFormat == 2) {
            uint3 rgb = uint3(clamp(floor(original.rgb*1023+.5) + change*4,0,1023));
            uint alpha = uint(floor(original.a*3+.5));
            packed = rgb.r | (rgb.g<<10) | (rgb.b<<20) | (alpha<<30);
        } else {
            uint3 rgb = uint3(clamp(codes+change,0,255));
            uint alpha = uint(floor(original.a*255+.5));
            packed = pixelFormat == 1 ? (rgb.b | (rgb.g<<8) | (rgb.r<<16)) : (rgb.r | (rgb.g<<8) | (rgb.b<<16));
            packed |= alpha<<24;
        }
        output.Store(pixel.y*pitch+pixel.x*4, packed);
    }
}
