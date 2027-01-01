#include "LightNodes.glsl"
// Stored light at one pixel. Blend the shared lookups that lie on this
// pixel's own surface. A detail too thin for them asks its own node.
vec3 storedLight(FrameHitPayload hit,ivec2 pixel,ivec2 size) {
    uint part=hit._pad1[0];
    if (part==0xffffffffu) return vec3(0.);
    vec3 p=PAYLOAD_POSITION(hit),n=PAYLOAD_NORMAL(hit);
    float width=pixelWidth(p,float(size.y));
    ivec2 grid=ivec2(spotGrid(uvec2(size)));
    vec2 xy=(vec2(pixel)-2.)*.25;
    ivec2 first=max(ivec2(0),ivec2(ceil(xy-1.5))),last=min(grid-1,ivec2(floor(xy+1.5)));
    vec4 sum=vec4(0.);
    for (int y=first.y;y<=last.y;++y)
    for (int x=first.x;x<=last.x;++x) {
        uvec2 word=readSpot(uint(y*grid.x+x));
        vec2 end=unpackHalf2x16(word.y);
        if (end.y==0.) continue;
        uvec2 q=spotPixel(uvec2(x,y),uvec2(size));
        uint j=q.y*uint(size.x)+q.x;
        if (hitRecords[j]._pad1[0]!=part) continue;
        vec3 m=PAYLOAD_NORMAL(hitRecords[j]),d=(PAYLOAD_POSITION(hitRecords[j])-p)/width;
        vec2 b=1.-abs(xy-vec2(x,y))/1.5;
        float w=smoothstep(.87,.98,dot(n,m))*(1.-smoothstep(.75,2.,max(abs(dot(d,n)),abs(dot(d,m)))))
               *b.x*b.x*b.y*b.y;
        sum+=w*vec4(unpackHalf2x16(word.x),end.x,1.);
    }
    float rays;
    return sum.w<1e-4 ? readNode(part,p,n,width,rays) : sum.rgb/sum.w;
}
