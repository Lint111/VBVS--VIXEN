// Local axes are columns, with the second axis along the branch.
mat3 organBasis(uint a) {
    vec3 y=brickVector(a+16u);
    vec3 x=normalize(cross(y,abs(y.y)<.9999 ? vec3(0,1,0) : vec3(0,0,1)));
    return mat3(x,y,cross(x,y));
}
float wind(uint a) {
    return .09*sin(.058*float(brickWord(brickHeader()-1u))+occupancyGrid[a+11u]);
}
vec3 toRest(uint a,vec3 p) {
    p.x-=wind(a)*(p.y-occupancyGrid[a+15u]);
    return p;
}
vec3 organPos(uint a,vec3 rest) {
    return transpose(organBasis(a))*(rest-brickVector(a+12u))/brickVector(a+20u)*vec3(.71,1.,.71);
}
float bud(vec3 q) {
    vec3 c=vec3(0,.29,0);
    float x=length(q-c)-.71,y=length(q+c)-.71;
    float h=clamp(.5+5.*(y-x),0.,1.);
    return mix(y,x,h)-.1*h*(1.-h);
}

// The streamed edge=8 path of brickscale1. Store the same two-float
// MipSample records beside each page in its fenced frame. Ordinals are
// root, eight 4-cell nodes and 64 two-cell nodes.
uint octant(uvec3 p,uint shift) {
    uvec3 bits=(p>>shift)&1u;
    return bits.x+2u*bits.y+4u*bits.z;
}
vec3 deltaCoord(uint a,vec3 rest) {
    return clamp(4.+(rest-brickVector(a+12u))/occupancyGrid[a+23u]*25.,0.,8.);
}
float deltaBrick(uint a,vec3 rest,uint level,float epsilon) {
    uint page=uint(abs(occupancyGrid[a+19u]));
    uint base=brickWord(brickHeader()+1u)-794u*page;
    float units=occupancyGrid[a+23u];
    vec3 coord=(rest-brickVector(a+12u))/units;
    vec3 q=abs(coord)-.16;
    float outside=max(q.x,max(q.y,q.z));
    if (outside>0.) {
        // An apron separates every changed voxel from the page edge.
        // Outside the page only additions can shorten a step.
        return occupancyGrid[a+19u]>0. ? -1e20 : (outside+.079)*units;
    }
    vec3 p=deltaCoord(a,rest);
    uvec3 cell=min(uvec3(p),uvec3(7));
    if(level>0u) {
        uint quarter=octant(cell,2u);
        uint ordinal=level>=3u ? 0u : level==2u ? 1u+quarter : 9u+8u*quarter+octant(cell,1u);
        float bound=occupancyGrid[base+648u+2u*ordinal]*units;
        if(bound>epsilon) return bound;
    }
    uint address=base+cell.x+8u*cell.y+72u*cell.z;
    vec2 x0=unpackHalf2x16(brickWord(address));
    vec2 x1=unpackHalf2x16(brickWord(address+8u));
    vec2 x2=unpackHalf2x16(brickWord(address+72u));
    vec2 x3=unpackHalf2x16(brickWord(address+80u));
    vec3 w=p-vec3(cell);
    vec2 pair=mix(mix(x0,x1,w.y),mix(x2,x3,w.y),w.z);
    return mix(pair.x,pair.y,w.x)*units;
}
float composeDelta(uint a,vec3 rest,float d,uint level) {
    float page=occupancyGrid[a+19u];
    if(page==0.) return d;
    // Quantized trilinear derivative <= 1.001 on each axis. Include
    // the rest-space wind shear before combining in world ray units.
    float value=.51*deltaBrick(a,rest,level,.001);
    return page>0. ? max(d,value) : min(d,value);
}
