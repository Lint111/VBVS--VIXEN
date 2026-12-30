#ifndef VIXEN_PART_DIRECTORY
#define VIXEN_PART_DIRECTORY
// The camera, transmission, shadow and shade variants share this ABI.
uint brickWord(uint address) { return floatBitsToUint(occupancyGrid[address]); }
vec3 brickVector(uint a) { return vec3(occupancyGrid[a],occupancyGrid[a+1u],occupancyGrid[a+2u]); }
uint brickHeader() { return uint(occupancyGrid.length())-21u; }
// Test the size before reading the tag at the start of the 565-word footer.
bool partDirectoryFits() { return uint(occupancyGrid.length()) >= 565u; }
bool partDirectoryTagged() { return brickWord(brickHeader()-543u) == 0x44524701u; }
bool hasPartDirectory() { return partDirectoryFits() && partDirectoryTagged(); }
uint partAddress(uint source) { return brickWord(brickHeader()+1u) + 24u*source; }
#endif
