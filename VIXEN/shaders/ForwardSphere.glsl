#ifndef VIXEN_FORWARD_SPHERE
#define VIXEN_FORWARD_SPHERE
// Project onto the ray before taking the chord. A distant tangent loses
// the entire discriminant in dot(center,dir)^2 - (dot(center,center)-r^2).
// Expand for subtraction, projection and the final rounded endpoints.
vec2 forwardSphere(vec3 center, float radius, vec3 dir) {
    float inv=1./dot(dir,dir);
    float t=dot(center,dir)*inv;
    vec3 perpendicular=fma(vec3(-t),dir,center);
    float guard=8.*1.1920929e-7*max(radius,max(abs(center.x),max(abs(center.y),abs(center.z))));
    float r=radius+guard;
    float d=length(perpendicular);
    if (d>r) return vec2(0.,-1.);
    float halfChord=sqrt((r-d)*(r+d)*inv);
    float pad=guard*sqrt(inv);
    return vec2(max(0.,t-halfChord-pad),t+halfChord+pad);
}
#endif
