// VIXEN's march and legacy render passes carry semantic hit metadata in the
// generated FrameHitPayload's padding slots. The payload declaration and
// channel offsets remain owned by RenderSystemTypes.glsl.
#ifndef VIXEN_FRAME_HIT_PAYLOAD_ACCESS_GLSL
#define VIXEN_FRAME_HIT_PAYLOAD_ACCESS_GLSL

#define HITRECORD_FLAG_HIT 0x1u
#define HITRECORD_FLAG_CELL_RESOLVED 0x2u
#define HITRECORD_FLAG_FAR_FIELD 0x4u
#define HITRECORD_FLAG_TRACE_EXHAUSTED 0x8u
#define HITRECORD_FLAG_SHADOW_TRACE_EXHAUSTED 0x10u

#define PAYLOAD_ALBEDO(payload) ((payload).color.value)
#define PAYLOAD_ROUGHNESS(payload) ((payload).roughness.value)
#define PAYLOAD_FLAGS(payload) ((payload)._pad0[0])
#define PAYLOAD_INSTANCE_INDEX(payload) ((payload)._pad0[1])
#define PAYLOAD_NORMAL(payload) ((payload).normal.value)
#define PAYLOAD_EMISSION(payload) ((payload).emission.value)
#define PAYLOAD_POSITION(payload) ((payload).position.value)
#define PAYLOAD_SHADOW_VISIBILITY(payload) ((payload).shadowVisibility.bits)
#define PAYLOAD_DEBUG_WORD(payload, index) ((payload)._pad2[index])

float PayloadHitDistance(FrameHitPayload value) {
    return uintBitsToFloat(value._pad0[2]);
}

void SetPayloadHitDistance(inout FrameHitPayload value, float hitDistance) {
    value._pad0[2] = floatBitsToUint(hitDistance);
}

float PayloadPrimaryFootprint(FrameHitPayload value) {
    return uintBitsToFloat(value.normal._pad0[0]);
}

void SetPayloadPrimaryFootprint(inout FrameHitPayload value, float footprint) {
    value.normal._pad0[0] = floatBitsToUint(footprint);
}

FrameHitPayload EmptyFrameHitPayload() {
    FrameHitPayload value;
    value.color.value = vec3(0.0);
    value.color._pad0[0] = 0u;
    value.roughness.value = 0.0;
    value._pad0[0] = 0u;
    value._pad0[1] = 0u;
    value._pad0[2] = 0u;
    value.normal.value = vec3(0.0);
    value.normal._pad0[0] = 0u;
    value.emission.value = 0.0;
    value._pad1[0] = 0u;
    value._pad1[1] = 0u;
    value._pad1[2] = 0u;
    value.position.value = vec3(0.0);
    value.position._pad0[0] = 0u;
    value.shadowVisibility.bits = 0u;
    value._pad2[0] = 0u;
    value._pad2[1] = 0u;
    value._pad2[2] = 0u;
    return value;
}

#endif
