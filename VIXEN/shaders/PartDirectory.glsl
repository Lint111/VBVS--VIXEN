#ifndef VIXEN_PART_DIRECTORY
#define VIXEN_PART_DIRECTORY
// The camera, transmission, shadow and shade variants share this ABI.
uint brickWord(uint address) { return floatBitsToUint(occupancyGrid[address]); }
vec3 brickVector(uint a) { return vec3(occupancyGrid[a],occupancyGrid[a+1u],occupancyGrid[a+2u]); }
uint brickHeader() { return uint(occupancyGrid.length())-21u; }
bool hasPartDirectory() {
    // The 21-word header follows the policy, source data and 519-word solar partition.
    return occupancyGrid.length() >= 565 && brickWord(brickHeader()-543u) == 0x44524701u;
}
uint partAddress(uint source) { return brickWord(brickHeader()+1u) + 24u*source; }
#endif
