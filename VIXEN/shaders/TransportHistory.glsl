// Reuse the geometric ping-pong only when the legacy reprojector is idle.
// Store incident shading separately from current-frame direct visibility.
// Finite nonnegative half pairs have a finite binary32 representation.
uint foldKey(uint k, uint value) {
    k=(k^value)*0x85ebca6bu;
    return k^(k>>16u);
}
uint surfaceKey(FrameHitPayload hit) {
    uint key=foldKey(hit.position._pad0[0],PAYLOAD_INSTANCE_INDEX(hit));
    key=foldKey(key,hit._pad1[0]);
    key=foldKey(key,lightingConfig.skyMode^floatBitsToUint(lightingConfig.skyGradientSlope));
    for (int c=0;c<3;c++) key=foldKey(key,floatBitsToUint(lightingConfig.skyColor[c]));
    key=foldKey(key,packUnorm4x8(vec4(PAYLOAD_ALBEDO(hit),PAYLOAD_ROUGHNESS(hit))));
    for (uint i=0u;i<2u;++i) {
        Light light=i==0u ? lights[0] : bodySun();
        key=foldKey(key,light.kind^floatBitsToUint(light.range));
        for (int c=0;c<3;c++) {
            key=foldKey(key,floatBitsToUint(light.radiance[c]));
            key=foldKey(key,floatBitsToUint(light.direction_or_position[c]));
        }
    }
    return key;
}

// Quantize the direction for storage only. Test angular distance after
// reprojection so adjacent bins on the same curve can share history.
uint encodeNormal10(vec3 n) {
    n/=max(dot(abs(n),vec3(1.)),1e-6);
    vec2 p=n.z<0. ? (1.-abs(n.yx))*mix(vec2(-1.),vec2(1.),greaterThanEqual(n.xy,vec2(0.))) : n.xy;
    uvec2 q=uvec2(round((p+1.)*15.5));
    return q.x|(q.y<<5u);
}
vec3 decodeNormal10(uint bits) {
    vec2 p=vec2(uvec2(bits,bits>>5u)&31u)/15.5-1.;
    vec3 n=vec3(p,1.-abs(p.x)-abs(p.y));
    n.xy-=sign(p)*max(0.,-n.z);
    return normalize(n);
}

// Keep the visibility estimate separate from bounce RGB. A frame with
// no photon is a zero for the flux integral. An untraced sky cell is
// missing information and must leave its prior alone.
vec3 accumulateTransport(FrameHitPayload hit,ivec2 pixel,ivec2 extent,vec4 value,float skyMass,bool history) {
    float sky=skyGradient((2./3.)*PAYLOAD_NORMAL(hit).y);
    vec3 bounce=vec3(0.);
    float age=1.;
    if (history) {
        vec3 previous=uintBitsToFloat(uvec3(hit._pad2[0],hit._pad2[1],hit._pad2[2]));
        vec4 clip=prevCameraConfig.prevViewProj*vec4(previous,1.);
        vec2 uv=clip.xy/max(clip.w,1e-6)*.5+.5;
        vec2 xy=uv*vec2(extent);
        float depth=dot(PAYLOAD_POSITION(hit)-pc.cameraPos,pc.cameraDir);
        uint key=surfaceKey(hit), tick=hit.color._pad0[0]&tickMask;
        if (tick>1u && clip.w>0. && all(greaterThanEqual(uv,vec2(0.))) &&
            all(lessThan(uv,vec2(1.))) && distance(xy,vec2(pixel)+.5)<64.) {
            vec4 h=imageLoad(worldPosHistoryImage,ivec2(xy));
            uint tag=floatBitsToUint(h.w);
            if (h.w>0. && (tag&0x7fffffu)==(foldKey(key,tick-1u)&0x7fffffu) &&
                dot(PAYLOAD_NORMAL(hit),decodeNormal10(floatBitsToUint(h.z)))>.96 &&
                abs(h.z-clip.w)<max(.0005,.002*clip.w)) {
                vec2 bs=unpackHalf2x16(floatBitsToUint(h.y));
                bounce=vec3(unpackHalf2x16(floatBitsToUint(h.x)),bs.x);
                sky=bs.y;
                bool moving=distance(xy,vec2(pixel)+.5)>.76 ||
                            distance(previous,PAYLOAD_POSITION(hit))>.0001;
                age=min(float(tag>>23u),moving ? 4. : 16.);
            }
        }
        bounce=mix(bounce,value.rgb,1./age);
        sky+=(value.a-skyMass*sky)/(15.+min(age,64.));
        // Store age+1 as a finite nonzero exponent with the 23-bit key
        // in the mantissa. The normal costs <0.013% depth precision.
        uint depthNormal=bitfieldInsert(floatBitsToUint(depth),encodeNormal10(PAYLOAD_NORMAL(hit)),0,10);
        uint nextTag=((uint(age)+1u)<<23u)|(foldKey(key,tick)&0x7fffffu);
        imageStore(worldPosHistoryOutput,pixel,vec4(
            uintBitsToFloat(packHalf2x16(bounce.rg)),uintBitsToFloat(packHalf2x16(vec2(bounce.b,sky))),
            uintBitsToFloat(depthNormal),uintBitsToFloat(nextTag)));
    } else {
        bounce=value.rgb;
        sky+=(value.a-skyMass*sky)/16.;
    }
    return PAYLOAD_ALBEDO(hit)*(skySource()*sky+bounce);
}
