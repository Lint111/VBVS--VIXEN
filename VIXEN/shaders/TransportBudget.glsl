// Workgroup-sized systematic samples. All lanes enter each optional wave,
// including dead paths with zero mass. The upper bound of 64*128 tickets
// keeps all products exact in uint. Integer phases avoid float CDF gaps.
shared uint weights[64];
shared float inverseProbability[64];
shared float inclusion[64];
shared uint remainingSlots;
uint phaseBelow(uint bound,uint seed) {
    // Reject the short prefix of uint32 space before reducing modulo bound.
    uint reject=(0u-bound)%bound;
    while (seed<reject) seed=scramble(seed+1u);
    return seed%bound;
}

float scheduleWave(uint weight,uint waves,uint phase,out float probability) {
    uint lane=gl_LocalInvocationIndex;
    weights[lane]=weight;
    inverseProbability[lane]=0.;
    inclusion[lane]=0.;
    barrier();
    if (lane==0u) {
        uint total=0u,live=0u;
        for (uint i=0u;i<64u;i++) {
            total+=weights[i];
            live+=uint(weights[i]>0u);
        }
        // Split the remaining cap in descending triangular proportions.
        // Unused tickets roll forward as paths escape or are absorbed.
        uint k=min(live,min(max(1u,2u*remainingSlots/(waves+1u)),remainingSlots-(waves-1u)));
        remainingSlots-=k;
        // Avoid a second serial scan when all remaining paths fit.
        if (k==live) {
            for (uint i=0u;i<64u;i++) {
                inclusion[i]=weights[i]>0u ? 1. : 0.;
                inverseProbability[i]=inclusion[i];
            }
            k=0u;
        }
        // Peel saturated probabilities. After removing a saturated entry
        // the common scale cannot decrease, so repeat until stable.
        for (uint roundIndex=0u;k>0u && roundIndex<64u;roundIndex++) {
            uint before=k;
            for (uint i=0u;i<64u && k>0u;i++) {
                uint w=weights[i];
                if (w>0u && k*w>=total) {
                    total-=w;
                    --k;
                    weights[i]=0u;
                    inverseProbability[i]=1.;
                    inclusion[i]=1.;
                }
            }
            if (before==k) break;
        }
        if (k>0u) {
            uint prefix=phaseBelow(total,phase);
            for (uint i=0u;i<64u;i++) {
                uint mass=k*weights[i];
                inclusion[i]=float(mass)/float(total);
                prefix+=mass;
                if (prefix>=total) {
                    inverseProbability[i]=float(total)/float(mass);
                    prefix-=total;
                }
            }
        }
    }
    barrier();
    float multiplier=inverseProbability[lane];
    probability=inclusion[lane];
    barrier();
    return multiplier;
}

float pilotScore(uint pilot,vec3 wi) {
    uint h=brickHeader();
    uvec2 size=transportExtent();
    uint id=PAYLOAD_INSTANCE_INDEX(hitRecords[pilot]);
    if (id==0xffffffffu) return 0.;
    vec3 p=PAYLOAD_POSITION(hitRecords[pilot]);
    vec3 n=PAYLOAD_NORMAL(hitRecords[pilot]);
    float detail=0., enclosure=0.;
    ivec2 center=ivec2(pilot%size.x,pilot/size.x);
    for (int i=0;i<4;i++) {
        ivec2 d=i<2 ? ivec2(i==0 ? 8 : -8,0) : ivec2(0,i==2 ? 8 : -8);
        ivec2 q=clamp(center+d,ivec2(0),ivec2(size)-1);
        uint other=uint(q.y)*size.x+uint(q.x);
        uint key=PAYLOAD_INSTANCE_INDEX(hitRecords[other]);
        if (key!=id) detail+=.25;
        if (key==0xffffffffu) continue;
        vec3 v=PAYLOAD_POSITION(hitRecords[other])-p;
        enclosure+=.25*max(0.,dot(v,n)/max(length(v),.0001));
    }
    return clamp(detail*occupancyGrid[h-13u]+enclosure*occupancyGrid[h-12u]+
                 max(0.,dot(wi,n))*occupancyGrid[h-11u],0.,1.);
}
