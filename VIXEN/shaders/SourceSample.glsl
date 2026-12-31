// Conditional reservoir at each split. The reciprocal of the product
// of the branch probabilities accounts for sampling a single source.
vec3 sampleSource(uint part,vec3 p,vec3 n,float footprint,uint seed) {
    uint h=brickHeader(),base=brickWord(h-19u),node=brickWord(h-20u);
    if (node==0u) return vec3(0.);
    float probability=1., scale=1.,energy=1.;
    vec3 translation=vec3(0.),tint=vec3(1.);
    for (;;) {
        uint a=base+node;
        vec3 delta=translation+scale*brickVector(a)-p;
        float d2=dot(delta,delta),radius=scale*occupancyGrid[a+7u];
        uint count=brickWord(a+16u);
        uint first=brickWord(a+11u);
        // Keep the angular extent down to a 1:16 radius/distance ratio.
        // Draw one surface cluster and keep its full selection PDF.
        if (count==0u || d2>256.*radius*radius) {
            if (d2<1e-10) return vec3(0.);
            vec3 dir=delta*inversesqrt(d2),axis=brickVector(a+4u);
            float facing=max(0.,dot(-dir,axis))+.25*max(0.,1.-length(axis));
            float incidence=max(0.,dot(dir,n));
            if (incidence*facing<=0.) return vec3(0.);
            float distance=sqrt(d2);
            Candidates list=Candidates(0u,brickWord(h-7u),0xffffffffu,0.,0.,0u);
            vec2 interval;
            uint blocker;
            // The cluster is a stand-in for a surface within its radius.
            // Test all geometry up to there, the emitter's own included.
            vec3 origin=p+n*surfaceClearance(part,0.,n,dir,footprint);
            float reach=max(0.,distance-max(radius,.0005));
            if (traceCandidates(list,origin,dir,vec2(0.,reach),true,false,
                vec3(0.),0.,blocker,interval)) return vec3(0.);
            vec3 flux=tint*brickVector(a+8u)*energy*occupancyGrid[a+3u];
            float density=facing*incidence/(3.14159265*max(d2,radius*radius)*probability);
            return flux*(density/3.14159265);
        }
        if (count==1u) {
            scale=occupancyGrid[a+15u];
            translation=brickVector(a+12u);
            tint=brickVector(a+8u);
            energy=occupancyGrid[a+3u]/occupancyGrid[base+first+3u];
            node=first;
            continue;
        }
        float total=0.,chosen=0.;
        for (uint i=0u;i<count;i++) {
            uint b=base+first+18u*i;
            float power=occupancyGrid[b+3u];
            if (power<=0.) continue;
            vec3 v=translation+scale*brickVector(b)-p;
            float r=scale*occupancyGrid[b+7u];
            // Face the likely receiver while retaining support for
            // variation within the finite cluster.
            float inv=inversesqrt(max(1e-10,dot(v,v)+r*r));
            vec3 axis=brickVector(b+4u);
            float facing=max(0.,dot(-v,axis)*inv)+.25*max(0.,1.-length(axis));
            float w=power*inv*inv*max(.025,facing)*max(.05,dot(n,v)*inv);
            total+=w;
            if (draw(seed)*total<w) { chosen=w; node=b-base; }
        }
        if (chosen<=0.) return vec3(0.);
        probability*=chosen/total;
    }
}
