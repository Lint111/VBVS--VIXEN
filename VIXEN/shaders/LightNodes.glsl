#ifndef VIXEN_LIGHT_NODES
#define VIXEN_LIGHT_NODES
// Light stored on world surfaces. A node is one cell of a part's own grid on
// one side of the surface. Its size follows the pixel size where it is seen,
// so near nodes are fine and far nodes coarse. Every sample adds to its node
// and to three wider parents. Direct sun visibility has its own word at
// the finest node's home slot. It never contributes to the indirect sum.
// Declare the buffer with LIGHT_NODE_MEMBERS after LightNodeLayout.glsl.
const uint nodeLevels=4u, nodeProbes=6u;
const float nodePixels=3., nodeScale=4096., nodeError=.05;
const vec3 luminanceWeights=vec3(.2126,.7152,.0722);

#include "PartDirectory.glsl"
uvec2 lightExtent() {
    return uvec2(occupancyGrid[brickHeader()-5u],occupancyGrid[brickHeader()-4u]);
}
bool observeWalks() { return (uint(nodes.length())&1u)!=0u; }
uint historyCount() {
    uvec2 size=lightExtent(),grid=(size+3u)/4u,cells=(size+7u)/8u;
    uint extra=observeWalks() ? ((3u*cells.x*cells.y*walksPerCell/4u+1u)|1u) : 0u;
    return uint(nodes.length())-extra-2u*((grid.x*grid.y+7u)/8u);
}
uvec2 readSpot(uint i) {
    uint j=historyCount()+i/4u;
    uvec4 pair=(i&2u)==0u ? nodes[j].flux : nodes[j].history;
    return (i&1u)==0u ? pair.xy : pair.zw;
}
uint stir(uint x) {
    x^=x>>16u; x*=0x7feb352du; x^=x>>15u; x*=0x846ca68bu;
    return x^(x>>16u);
}
float pixelWidth(vec3 p,float rows) {
    return max(1e-6,2.*distance(p,pc.cameraPos)*tan(radians(pc.fov*.5))/rows);
}
int nodeLevel(float width) { return int(ceil(log2(nodePixels*width))); }
struct NodeKey { uint home,key; };
uint partRevision(uint part) {
    uint s=summaryLink(treeTerminal(part));
    return stir(brickWord(s+2u)^stir(brickWord(s+3u)));
}
NodeKey nodeAt(uint part,vec3 p,vec3 n,int level) {
    uint a=partAddress(part);
    ivec3 c=ivec3(floor((p-brickVector(a))*exp2(-float(level))));
    vec3 d=abs(n);
    uint axis=d.x>=max(d.y,d.z) ? 0u : (d.y>=d.z ? 1u : 2u);
    uint side=2u*axis+uint(n[axis]<0.);
    uint j=summaryLevel(part,exp2(float(level))/nodePixels);
    if (j!=noSummary && j!=treeTerminal(part)) {
        uint s=summaryAddress(j);
        if ((brickWord(s+14u)|brickWord(s+15u))==0u) return NodeKey(0xffffffffu,0u);
        uint key=stir(brickWord(s+14u)^stir(brickWord(s+15u))^side);
        key=stir(key^brickWord(s+11u)^stir(brickWord(s+12u)));
        return NodeKey(key&(historyCount()-1u),stir(key^uint(level))|2u);
    }
    uint h=stir(part^stir(partRevision(part)^0x51u));
    h=stir(h^uint(level+64)^(side<<8u));
    h=stir(h^uint(c.x)); h=stir(h^uint(c.y)); h=stir(h^uint(c.z));
    return NodeKey(h&(historyCount()-1u),stir(h^0x9e3779b9u^uint(c.x*31+c.y*17+c.z))|2u);
}
const uint noNode=0xffffffffu;
const uint sunLit=1u, sunDark=2u, sunEdge=3u;
uint sunStamp() { return brickWord(brickHeader()-1u)<<2u; }
uint findNode(NodeKey at) {
    if (at.home==noNode) return noNode;
    for (uint k=0u;k<nodeProbes;++k) {
        uint j=(at.home+k)&(historyCount()-1u);
        uint old=nodes[j].history.x;
        if (old==at.key) return j;
        if (old==0u) return noNode;
    }
    return noNode;
}
// Variance of a node's samples relative to its squared mean.
float nodeSpread(uint j,vec4 mean) {
    float m=dot(mean.rgb,luminanceWeights)+.004;
    return max(0.,float(nodes[j].history.z)/(256.*mean.w)-m*m)/(m*m);
}
vec4 nodeMean(uint j) {
    if (j==noNode) return vec4(0.);
    uvec4 e=nodes[j].flux;
    if (e.w==0u || e.w>0x7fffffffu) return vec4(0.);
    return vec4(vec3(e.xyz)/(nodeScale*float(e.w)),float(e.w));
}
// One level, blended between its four neighbours along the surface.
vec4 blendLevel(uint part,vec3 p,vec3 n,int level) {
    float size=exp2(float(level));
    vec3 f=fract((p-brickVector(partAddress(part)))/size-.5),d=abs(n);
    int axis=d.x>=max(d.y,d.z) ? 0 : (d.y>=d.z ? 1 : 2),u=(axis+1)%3,v=(axis+2)%3;
    vec4 sum=vec4(0.);
    float total=0.;
    for (int k=0;k<4;++k) {
        float a=(k&1)!=0 ? 1.-f[u] : -f[u],b=(k>>1)!=0 ? 1.-f[v] : -f[v];
        vec3 q=p;
        q[u]+=a*size;
        q[v]+=b*size;
        q[axis]-=(n[u]*a+n[v]*b)*size/n[axis];
        uint j=findNode(nodeAt(part,q,n,level));
        if (j==noNode) continue;
        uvec4 e=nodes[j].flux;
        if (e.w==0u || e.w>0x7fffffffu) continue;
        float w=(1.-abs(a))*(1.-abs(b)),rays=float(e.w);
        sum+=w*vec4(vec3(e.xyz)/(nodeScale*rays),rays);
        total+=w;
    }
    return total>.01 ? sum/total : vec4(0.);
}
// Mean light and the number of samples behind it. A node with few samples
// leans on its parents, so new surface starts from a coarse answer.
vec3 readNode(uint part,vec3 p,vec3 n,float width,out float rays) {
    vec3 light=vec3(0.);
    float left=1.,spread=1e9;
    vec4 last=vec4(0.);
    rays=0.;
    int level=nodeLevel(width);
    for (uint k=0u;k<nodeLevels;++k) {
        vec4 now;
        if (k==0u) {
            uint j=findNode(nodeAt(part,p,n,level));
            now=nodeMean(j);
            if (now.w==0.) continue;
            // The first samples of a node can all miss a small bright place.
            // They then agree and are all too dark. The widest parent has seen
            // that place, so its spread counts until the node has its own.
            spread=nodeSpread(j,now);
            uint wide=findNode(nodeAt(part,p,n,level+int(nodeLevels)-1));
            vec4 all=nodeMean(wide);
            if (all.w>now.w) spread=max(spread,mix(nodeSpread(wide,all),spread,now.w/(now.w+64.)));
        } else {
            now=blendLevel(part,p,n,level+int(k));
            if (now.w==0.) continue;
        }
        last=now;
        // Enough samples for this relative error at the variance seen. Even
        // light settles in a few samples, rare light keeps its parents.
        float enough=clamp((min(spread,64.)+4./(last.w+1.))/(nodeError*nodeError),8.,4096.);
        float w=k+1u==nodeLevels ? 1. : min(1.,last.w/enough);
        light+=left*w*last.rgb;
        rays+=left*last.w;
        left*=1.-w;
        if (left<=.02) break;
    }
    // Whatever is missing takes the coarsest answer found.
    return last.w>0. ? light+left*last.rgb : vec3(0.);
}

// One lookup per 4x4 pixels, made once in its own pass. All pixels around it
// share the answer. The surface it belongs to is the camera hit there.
uvec2 spotGrid(uvec2 size) { return (size+3u)/4u; }
uvec2 spotPixel(uvec2 spot,uvec2 size) { return min(4u*spot+2u,size-1u); }
#endif
