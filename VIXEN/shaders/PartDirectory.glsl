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
// Camera and solar tiles retain part ids (including the coverage mask).
// Resident rays and either tile list enter the same summary through that id.
uint treeBase() { return brickWord(brickHeader()-8u); }
uint treeCount() { return brickWord(brickHeader()-7u); }
uint terminalBase() { return treeBase()+12u*treeCount(); }
uint treeTerminal(uint part) { return brickWord(terminalBase()+part); }
uint summaryLink(uint node) { return treeBase()+8u*treeCount()+4u*node; }
uint summaryAddress(uint node) { return brickWord(summaryLink(node)+1u); }
const uint noSummary=0xffffffffu;
uint summaryLevel(uint part,float footprint) {
    uint j=treeTerminal(part),best=noSummary;
    while (j!=noSummary) {
        uint a=summaryAddress(j);
        if (a!=noSummary) {
            if ((brickWord(a+13u)&1u)==0u || occupancyGrid[a+3u]>footprint) break;
            best=j;
        }
        j=brickWord(summaryLink(j));
    }
    return best;
}
vec3 summaryColour(uint node) {
    uint a=summaryAddress(node);
    return vec3(unpackHalf2x16(brickWord(a+5u)),unpackHalf2x16(brickWord(a+6u)).x);
}
bool summarySolid(uint node,out vec3 low,out vec3 high) {
    uint a=summaryAddress(node),b=treeBase()+8u*node;
    if (a==noSummary) return false;
    vec3 l=brickVector(b),extent=brickVector(b+4u)-l;
    for (uint k=0u;k<3u;++k) {
        vec2 pair=unpackUnorm2x16(brickWord(a+k));
        low[k]=l[k]+extent[k]*pair.x;
        high[k]=l[k]+extent[k]*pair.y;
    }
    return all(lessThan(low,high));
}
#endif
