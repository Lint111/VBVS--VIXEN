// Writers of the light nodes. All sums are integers, so order never matters.
uint claimNode(NodeKey at,uint tick) {
    if (at.home==noNode) return noNode;
    uint oldest=noNode,age=30u,oldKey=0u;
    for (uint k=0u;k<nodeProbes;++k) {
        uint j=(at.home+k)&(historyCount()-1u);
        uint old=nodes[j].history.x;
        if (old==0u) old=atomicCompSwap(nodes[j].history.x,0u,at.key);
        if (old==0u || old==at.key) return j;
        uint idle=tick-nodes[j].history.y;
        if (old!=1u && idle>age && idle<0x7fffffffu) { oldest=j; age=idle; oldKey=old; }
    }
    // Memory is fixed. Take the place of the node unused for longest.
    if (oldest==noNode || atomicCompSwap(nodes[oldest].history.x,oldKey,1u)!=oldKey) return noNode;
    nodes[oldest].flux=uvec4(0u);
    nodes[oldest].history.yzw=uvec3(tick,0u,tick);
    memoryBarrierBuffer();
    nodes[oldest].history.x=at.key;
    return oldest;
}
// Forget part of the past. Two lanes may shrink one node at the same time, so
// scale each sum in place. A subtraction of old values could pass zero.
#define SCALE_SUM(sum,keep) { uint old=atomicAdd(sum,0u); \
    for (int tries=0;tries<16;++tries) { \
        uint seen=atomicCompSwap(sum,old,uint(float(old)*(keep))); \
        if (seen==old) break; \
        old=seen; } }
void shrinkNode(uint j,float keep) {
    for (int c=0;c<4;++c) SCALE_SUM(nodes[j].flux[c],keep)
    SCALE_SUM(nodes[j].history.z,keep)
}

// What moved. Each tick has a row for the sources and a short list of boxes,
// each covering the old and the new place of one part.
uint movedRow(uint tick) { return (tick%movedTicks)*(movedMax+1u); }
void trackPart(uint id,uint tick) {
    if (id>=lightPartCount) return;
    LightNode old=parts[id];
    // A part that left the scene leaves its old box behind.
    bool here=id<brickWord(brickHeader()+15u);
    if (!here && old.history.w==0u) return;
    vec3 low=uintBitsToFloat(old.flux.xyz),high=uintBitsToFloat(old.history.xyz);
    uint version=0u;
    if (here) {
        uint a=partAddress(id);
        low=brickVector(a);
        high=brickVector(a+4u);
        version=partRevision(id);
    }
    vec3 oldLow=uintBitsToFloat(old.flux.xyz),oldHigh=uintBitsToFloat(old.history.xyz);
    if (old.history.w!=0u && (!here || oldLow!=low || oldHigh!=high || old.flux.w!=version)) {
        uint row=movedRow(tick),slot=atomicAdd(moved[row].flux.x,1u);
        if (slot<movedMax)
            moved[row+1u+slot]=LightNode(uvec4(floatBitsToUint(min(low,oldLow)),0u),
                                         uvec4(floatBitsToUint(max(high,oldHigh)),0u));
    }
    parts[id]=LightNode(uvec4(floatBitsToUint(low),version),uvec4(floatBitsToUint(high),uint(here)));
}
// The newest recent tick with a moved box on this segment, or zero.
uint changeOn(vec3 p,vec3 dir,float end,uint tick) {
    vec3 inv=1./mix(dir,vec3(1e-9),lessThan(abs(dir),vec3(1e-9)));
    for (uint k=0u;k<8u && k<tick;++k) {
        uint row=movedRow(tick-k),count=moved[row].flux.x;
        if (count>movedMax) return tick-k; // too many to list
        for (uint i=0u;i<count;++i) {
            vec3 a=(uintBitsToFloat(moved[row+1u+i].flux.xyz)-p)*inv;
            vec3 b=(uintBitsToFloat(moved[row+1u+i].history.xyz)-p)*inv;
            vec3 lo=min(a,b),hi=max(a,b);
            if (max(max(lo.x,lo.y),max(lo.z,0.))<=min(min(hi.x,hi.y),min(hi.z,end))) return tick-k;
        }
    }
    return 0u;
}
LightNode sourceState() {
    vec3 sun=directEnd()>1u ? directLight(1u).direction_or_position : vec3(0.);
    float direct=0.;
    for (uint i=1u;i<directEnd();++i) direct+=dot(directLight(i).radiance,luminanceWeights)*float(i);
    return LightNode(uvec4(0u,floatBitsToUint(sun)),
        uvec4(floatBitsToUint(direct),floatBitsToUint(dot(skySource(),luminanceWeights)),0u,1u));
}
// How many old samples stay useful after the sources changed. A slow sunset
// keeps most of them, a switched lamp keeps two.
uint keepAfterSources(uint tick) {
    LightNode old=moved[movedRow(tick-1u)],now=sourceState();
    if (tick<3u || old.history.w==0u) return 0xffffffffu;
    float turn=distance(uintBitsToFloat(old.flux.yzw),uintBitsToFloat(now.flux.yzw));
    vec2 x=uintBitsToFloat(old.history.xy),y=uintBitsToFloat(now.history.xy);
    vec2 power=abs(x-y)/max(max(x,y),vec2(1e-6));
    float change=max(8.*turn,max(power.x,power.y));
    return change<=0. ? 0xffffffffu : uint(2./clamp(change,1./512.,1.));
}
// One lane of the gather keeps this tick's sources and empties the next list.
void turnSources(uint tick) {
    LightNode now=sourceState();
    uint row=movedRow(tick);
    moved[row].flux.yzw=now.flux.yzw;
    moved[row].history=now.history;
    moved[movedRow(tick+1u)]=LightNode(uvec4(0u),uvec4(0u));
}

const uint nodeWindow=1024u, nodeKeep=32u;
void depositNodes(uint part,vec3 p,vec3 n,float width,vec3 light,uint keep,uint changed,uint tick,uint seed) {
    float lum=min(8.,dot(light,luminanceWeights));
    int level=nodeLevel(width);
    for (uint k=0u;k<nodeLevels;++k) {
        uvec3 dice=uvec3(stir(seed+3u*k),stir(seed+3u*k+1u),stir(seed+3u*k+2u))>>8u;
        vec3 u=vec3(dice)*(1./16777216.);
        // Spread each sample over one node width. The grid leaves no steps.
        vec3 shift=(u-.5)*exp2(float(level+int(k)));
        shift-=n*dot(n,shift);
        uint j=claimNode(nodeAt(part,p+shift,n,level+int(k)),tick);
        if (j==noNode) continue;
        atomicMax(nodes[j].history.y,tick);
        if (changed!=0u && nodes[j].history.w<changed && atomicExchange(nodes[j].history.w,tick)<changed) {
            uint rays=nodes[j].flux.w;
            if (rays>keep) shrinkNode(j,float(keep)/float(rays));
        }
        // Round up or down by chance, so dim light is not lost.
        uvec3 q=uvec3(floor(min(light,vec3(63.))*nodeScale+u.zxy));
        for (int c=0;c<3;++c) atomicAdd(nodes[j].flux[c],q[c]);
        atomicAdd(nodes[j].history.z,uint(floor(lum*lum*256.+u.y)));
        if (atomicAdd(nodes[j].flux.w,1u)+1u==nodeWindow) shrinkNode(j,.5);
    }
}
