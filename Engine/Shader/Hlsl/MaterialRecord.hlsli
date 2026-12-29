#ifndef CUE_MATERIAL_RECORD
#define CUE_MATERIAL_RECORD

// A 128-byte record indexes an optional program in the same buffer.
struct MaterialRecord
{
    float4 baseColor;
    uint textureIndex;
    // 0 = legacy, 1 = factors, otherwise texture slot + 1.
    uint metallicRoughnessBinding;
    float metallic;
    float roughness;
    uint alphaMode;
    float alphaCutoff;
    uint normalTexture;
    uint emissiveTexture;
    uint occlusionTexture;
    float3 emissive;
    float normalScale;
    float occlusionStrength;
    float anisotropy;
    float clearCoat;
    float coatRoughness;
    float sheen;
    float anisotropyRotationDegrees;
    float coatNormalScale;
    float3 sheenColor;
    float sheenRoughness;
    uint anisotropyTexture;
    uint coatNormalTexture;
    uint textureExtent;
    uint textureLevels;
};

ByteAddressBuffer materialData : register(t3);

MaterialRecord load_material(uint a_index)
{
    return materialData.Load<MaterialRecord>(a_index * 128u);
}
#endif
