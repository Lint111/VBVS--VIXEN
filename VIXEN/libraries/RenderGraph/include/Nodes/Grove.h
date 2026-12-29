#pragma once
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>

// A window of the logical lattice can be regenerated in any order.
// All coordinates in the recipe are absolute, even across window edges.
namespace Grove {
constexpr uint32_t Plant = 0x47524f56, Soil = Plant+1;
constexpr int Width = 64;
struct World {
    uint32_t seed, word, side, lastRain, lastFire;
    int32_t cellX, cellZ;
    uint32_t cleared;
};
static_assert(sizeof(World)==32);

inline uint32_t Mix(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu;
    return x ^ (x >> 16);
}

inline float Fraction(uint32_t key) { return float(Mix(key)>>8) / 16777216.f; }
inline uint32_t Seed(const World& w,int x,int z) {
    return Mix(w.seed ^ (uint32_t(x)*0x9e3779b9u)) ^ Mix(uint32_t(z)+w.word);
}

inline float Water(const World& w,int x,int z) {
    float basin = Fraction(Seed(w,int(std::floor(x*.125)),int(std::floor(z*.125))));
    return .55f*basin + .45f*Fraction(w.lastRain ^ Seed(w,x,z));
}

inline float Growth(const World& w,int x,int z) {
    float light = 1.f-.32f*Water(w,x-1,z)-.18f*Water(w,x,z-1);
    float survival = Fraction(Seed(w,x,z)^w.lastFire) < .1f ? .55f : 1.f;
    return (.6f + .9f*Water(w,x,z))*light*survival;
}

// Each instance is a parameterised union. The stem feeds a varying whorl
// of branches. New leaves start exactly at the preceding branch's tip.
template<class Emit>
inline void Expand(const float* p,bool coarse,Emit emit) {
    const float height=p[0], radius=.026f+.011f*p[1];
    const glm::vec3 up(0,1,0);
    emit(up*(height*.5f), up, glm::vec3(radius,height*.52f,radius), false);
    if (coarse) {
        emit(up*(height*.69f), up, glm::vec3(.32f,height*.35f,.32f), true);
        return;
    }
    const int branches=int(p[2]);
    for (int j=0; j<branches; ++j) {
        float angle=p[3]+j*(2.4f+p[4]*.3f);
        glm::vec3 radial(std::cos(angle),0,std::sin(angle));
        glm::vec3 start=up*(height*(.27f+.58f*float(j)/branches));
        glm::vec3 twig=radial*(.12f+.11f*p[1]) + up*(height*(.16f+.09f*p[4]));
        glm::vec3 tip=start+twig;
        emit((start+tip)*.5f,glm::normalize(twig),glm::vec3(.014f,.53f*glm::length(twig),.014f),false);
        glm::vec3 axis=glm::normalize(radial+up*(.18f+.7f*p[4]));
        float length=.13f+.105f*p[1];
        emit(tip+(.94f*length)*axis,axis,glm::vec3(.045f+.05f*p[4],length,.006f),true);
    }
}
}
