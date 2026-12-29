#include "ReceiverSky.glsl"
#include "WorldIncident.glsl"

// Camera hits never fetch across an owner change. Fade support toward
// creases and disjoint sheets, allowing depth variation along a slope.
float sheetWeight(uint slot,uint owner,vec3 p,vec3 n,float width) {
    if (PAYLOAD_INSTANCE_INDEX(hitRecords[slot])!=owner) return 0.;
    vec3 m=PAYLOAD_NORMAL(hitRecords[slot]);
    vec3 v=(PAYLOAD_POSITION(hitRecords[slot])-p)/width;
    float plane=max(abs(dot(n,v)),abs(dot(m,v)));
    return smoothstep(.93,.995,dot(n,m))*(1.-smoothstep(.5,1.5,plane))
        *(1.-smoothstep(144.,576.,dot(v,v)));
}

// A quadratic B-spline over the sparse sky cells shares visibility
// smoothly across a whole cell boundary. Keep absent samples weightless.
// RGB contains flux density. Alpha and skyMass are the numerator and
// denominator of an independent estimate of the visible sky.
vec4 incidentPower(FrameHitPayload hit,ivec2 pixel,ivec2 extent,out float skyMass) {
    vec3 p=PAYLOAD_POSITION(hit), n=PAYLOAD_NORMAL(hit);
    vec3 view=pc.cameraPos-p;
    float z=max(-dot(view,pc.cameraDir),1e-5);
    float width=max(z*2.*tan(radians(pc.fov*.5))/float(extent.y),1e-6);
    vec3 power=worldPower(hit._pad1[0],p,n);
    float sky=0.;
    skyMass=0.;
    ivec2 center=pixel&~7;
    vec2 f=vec2(pixel-center-4)*.125;
    vec2 kernel[3]=vec2[3](.5*(.5-f)*(.5-f),.75-f*f,.5*(.5+f)*(.5+f));
    for(int i=0;i<9;i++) {
        ivec2 d=ivec2(i%3,i/3);
        ivec2 block=center+8*(d-1);
        if (any(lessThan(block,ivec2(0))) || any(greaterThanEqual(block,extent))) continue;
        ivec2 xy=min(block+4,extent-1);
        uint slot=uint(xy.y*extent.x+xy.x);
        uint mark=hitRecords[slot].color._pad0[0];
        if ((mark&skySampled)==0u) continue;
        float weight=kernel[d.x].x*kernel[d.y].y*
            sheetWeight(slot,PAYLOAD_INSTANCE_INDEX(hit),p,n,width);
        skyMass+=weight;
        if ((mark&skyEscaped)!=0u)
            sky+=weight*skyGradient(float((mark>>24u)&63u)/31.5-1.);
    }
    // A rare path with a large reciprocal PDF can otherwise dominate
    // hundreds of pixels. Soft-knee the estimate, preserving hue.
    float peak=max(power.r,max(power.g,power.b));
    power/=1.+peak;
    return vec4(power,sky);
}

vec3 skySource() {
    // The background may be much darker than the scene's declared fill.
    // Lift luminance to the declared ambient level. The measured
    // visibility applies to the entire source, including the neutral part.
    vec3 color=lightingConfig.skyColor;
    float fill=lights[0].kind==2u ? lights[0].radiance.r : 0.;
    return color+max(0.,fill-dot(color,vec3(.2126,.7152,.0722)));
}
