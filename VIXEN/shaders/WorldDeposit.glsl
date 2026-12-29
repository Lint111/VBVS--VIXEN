// Shared receiver accumulation for analytic sampling and transport.
void requestTile(uint id,uint role) {
    atomicMax(tiles[id].request,role);
}
void depositWorld(uint id,vec3 p,vec3 n,vec3 watts) {
    vec3 extent;
    vec3 q=tileCoord(id,p,extent);
    uint j=tileCell(id,uvec3(clamp(floor(q+.5),0.,3.)));
    vec3 face=extent.yzx*extent.zxy;
    vec3 ratio=abs(n)/face;
    float factor=max(ratio.x,max(ratio.y,ratio.z))/3.14159265;
    uvec3 value=uvec3(clamp(round(watts*(65536.*factor)),vec3(0.),vec3(4294967040.)));
    if (all(equal(value,uvec3(0)))) return;
    for (int c=0;c<3;++c) {
        uint old=atomicAdd(irradiance[j].flux[c],value[c]);
        if (old>0xffffffffu-value[c]) {
            atomicMax(irradiance[j].flux[c],0xffffffffu);
            atomicAdd(tileStats[6],1u);
        }
    }
    // Choose a deterministic sheet when the coarse grid aliases two
    // surfaces. This key also rejects taps across a thin wall.
    atomicMax(irradiance[j].flux.w,packSnorm4x8(vec4(n,1.)));
}
