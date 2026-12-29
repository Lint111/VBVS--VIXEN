vec3 worldPower(uint tile,vec3 p,vec3 n) {
    if (tile==0xffffffffu) return vec3(0.);
    vec3 extent;
    vec3 coord=tileCoord(tile,p,extent);
    vec3 pos=clamp(coord,0.,3.);
    uvec3 base=min(uvec3(pos),uvec3(2));
    vec3 t=pos-vec3(base);
    vec3 sum=vec3(0.);
    for (uint i=0u;i<8u;i++) {
        uvec3 corner=uvec3(i,i>>1u,i>>2u)&1u;
        vec4 tap=irradiance[tileCell(tile,base+corner)].history;
        vec3 w=mix(1.-t,t,vec3(corner));
        vec3 axis=unpackSnorm4x8(floatBitsToUint(tap.w)).xyz;
        vec3 span=(vec3(base+corner)-coord)*extent;
        float distance=abs(dot(span,n))/max(1e-6,dot(abs(n),extent));
        float weight=w.x*w.y*w.z*smoothstep(.65,.94,dot(n,axis))*
                     (1.-smoothstep(.5,1.,distance));
        sum+=tap.xyz*weight;
    }
    return sum;
}
