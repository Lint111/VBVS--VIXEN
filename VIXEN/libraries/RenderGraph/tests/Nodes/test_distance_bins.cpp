#include <gtest/gtest.h>

#include "Nodes/DistanceBricks.h"
#include "Nodes/LightNodeCache.h"
#include "Nodes/NodeSummary.h"
#include "Nodes/PartDirectory.h"
#include "Nodes/ProbeLayout.h"
#include "Nodes/Common/ResolveDeviceBudgets.h"
#include "Settings/RenderSettings.h"

namespace {
TEST(LightNodeBudget, AutomaticTargetKeepsWalksAt1080pAnd4KWithMultipleLights) {
    const auto& settings = Vixen::RenderGraph::DefaultRenderSettings();
    ASSERT_EQ(settings.photon_gi_settings.frame_ray_cap, 0u);
    const auto target = Vixen::RenderGraph::ResolveRayTarget(settings.device_budgets,
        settings.photon_gi_settings.frame_ray_cap, 1398101, 0, 0., 0., 0);
    ASSERT_GT(target, 0u);
    for (VkExtent2D size : {VkExtent2D{1920,1080}, VkExtent2D{3840,2160}}) {
        for (auto lights : {2u, 3u, 4u}) {
            auto budget = LightNodeCache::Budget(size.width, size.height, lights,
                true, target, settings.photon_gi_settings.bounce_max);
            EXPECT_GT(budget.mandatory, target);
            EXPECT_GT(budget.launches, 0u);
            EXPECT_LT(budget.launches, LightNodeCache::Walks(size.width, size.height));
        }
    }
}

TEST(LightNodeBudget, SmallExtentDoesNotReserveFullHistory) {
    using namespace LightNodeCache;
    EXPECT_LT(Bytes(64,64),Bytes(1920,1080)-VkDeviceSize(Spots(1920,1080))*spotBytes);
    EXPECT_EQ(Bytes(65,65)%nodeBytes,0u);
    const auto base=fixedBytes+SpotBytes(1920,1080);
    EXPECT_EQ(Bytes(1920,1080,base+1000*nodeBytes),base+512*nodeBytes);
    EXPECT_THROW(Bytes(1920,1080,base),std::length_error);
    for (uint32_t edge:{1,8,65,1280,3840}) {
        EXPECT_EQ((Bytes(edge,edge)/nodeBytes)%2,0u);
        EXPECT_EQ((ObservationBytes(edge,edge)/nodeBytes)%2,1u);
        EXPECT_GE(ObservationBytes(edge,edge),(3ull*Walks(edge,edge)+1)*spotBytes);
    }
}

TEST(LightNodeBudget, OverloadReducesTheRotatingSetGradually) {
    using LightNodeCache::Budget;
    const auto full = Budget(1920,1080,1,false,6000000,4);
    const auto two = Budget(1920,1080,2,false,6000000,4);
    const auto three = Budget(1920,1080,3,false,6000000,4);
    EXPECT_EQ(full.launches, 129600u);
    EXPECT_GT(full.launches,two.launches);
    EXPECT_GT(two.launches,three.launches);
    EXPECT_EQ(Budget(1920,1080,1,true,6000000,4).launches,two.launches);
    EXPECT_GT(three.launches,0u);
    EXPECT_EQ(three.spare,0u);
    const auto uhd = Budget(3840,2160,2,true,6000000,4);
    EXPECT_GT(uhd.launches,0u);
    EXPECT_LT(uhd.launches,LightNodeCache::Walks(3840,2160));
    EXPECT_EQ(uhd.mandatory,3840u*2160*4);
    EXPECT_EQ(uhd.total,uhd.mandatory+12*uhd.launches);
    EXPECT_EQ(uhd.spare,0u);
}

TEST(LightNodeBudget, OnlyCompleteWalksAreLaunched) {
    using LightNodeCache::Budget;
    constexpr uint32_t reserve = 1920 * 1080 * 3;
    EXPECT_EQ(Budget(1920,1080,2,false,1,4).launches,1u);
    EXPECT_EQ(Budget(0,1080,2,false,1,4).launches,0u);
    const auto below = Budget(1920,1080,2,false,reserve-1,4);
    const auto above = Budget(1920,1080,2,false,reserve+1,4);
    EXPECT_GT(below.launches,0u);
    EXPECT_LE(above.launches-below.launches,1u);
    EXPECT_EQ(above.total-reserve,12*above.launches);
    EXPECT_EQ(Budget(8,8,1,false,177,4).spare,1u);
}

using namespace Vixen::RenderGraph::DistanceBricks;

constexpr Projection camera{{1,0,0}, {0,1,0}, {0,0,1}, {}, {1,1}, {1,1}, {2,2}, true};

Part Box(float z) {
    Part p{};
    p.low = {-1,-1,z};
    p.high = {1,1,z+1};
    return p;
}

TEST(DistanceBins, EyePlaneAndDenseOverlapsRemainOrdered) {
    std::vector<Part> parts{Box(-2.f)};
    for (int i = 511; i >= 0; --i) parts.push_back(Box(i - .5f));
    auto bins = Bin(SpatialTree(parts), camera);
    ASSERT_EQ(bins.offsets.size(), 5u);
    for (size_t i = 0; i < 4; ++i) {
        ASSERT_EQ(bins.offsets[i+1] - bins.offsets[i], 512u);
        for (uint32_t j = 0; j < 512; ++j) {
            auto entry = bins.entries.at(bins.offsets[i]+j);
            EXPECT_EQ(entry.part & 0xffffu, 512u-j);
            EXPECT_NE(entry.part >> 16, 0u);
            if (j == 0) EXPECT_EQ(entry.part >> 16, 0xffffu);
        }
    }
}

TEST(DistanceBins, JitterCrossesTileBoundaryButNotDistantSubtiles) {
    Part p{};
    p.low = {.04f,.04f,1};
    p.high = {.06f,.06f,1.1f};
    auto bins = Bin(SpatialTree(std::span(&p,1)), camera);
    ASSERT_EQ(bins.entries.size(), 4u);
    EXPECT_EQ(bins.entries.front().part >> 16, 0x8000u);
    EXPECT_EQ(bins.entries.back().part >> 16, 1u);
}

TEST(DistanceBins, AdaptiveSunPartitionsKeepAllSubtiles) {
    auto sun = camera;
    sun.perspective = false;
    sun.scale = glm::vec2(.0001f);
    sun.size = glm::ivec2(Side);
    const std::vector<Part> parts{Box(-2.f)};
    SunCuts cuts(parts, sun);
    ASSERT_TRUE(cuts.active);
    auto bins = Bin(SpatialTree(parts), sun, &cuts);
    ASSERT_EQ(bins.entries.size(), Side * Side);
    for (auto entry : bins.entries) ASSERT_EQ(entry.part >> 16, 0xffffu);
}

TEST(SpatialTree, BoundUsesSurfaceAreaAndIntersectionCost) {
    auto p=Box(0);
    p.low=glm::vec3(-1);
    p.high=glm::vec3(1);
    p.chooseBound({},1);
    EXPECT_EQ(p.bound.kind(),RayBound::Kind::Sphere);
    // The sphere has less area but loses once weighted by the test cost.
    p.chooseBound({},1.38f);
    EXPECT_EQ(p.bound.kind(),RayBound::Kind::Box);
    p.high={200,.01f,.01f};
    p.chooseBound({},101);
    EXPECT_EQ(p.bound.kind(),RayBound::Kind::Box);
}

TEST(SpatialTree, EmptySceneHasNoCandidates) {
    const SpatialTree tree({});
    EXPECT_TRUE(tree.nodes.empty());
    const auto list=Bin(tree,camera);
    EXPECT_TRUE(list.entries.empty());
    EXPECT_EQ(list.offsets,std::vector<uint32_t>(5,0));
}

TEST(SpatialTree, WindBlownFoliageHasValidSummariesWithoutSolidInteriors) {
    using namespace Vixen::SVO;
    BodyInstanceGpu body{};
    SetInstanceTranslationScale(body,{0,0,0},1.f);
    body.material.color[1]=.75f;
    const float inputs[]={2.f,.6f,12.f,.3f,.5f,0.f};
    Layout frame{};
    frame.selection={Grove::Plant};
    Grove::Expand(inputs,false,[&](glm::vec3 center,glm::vec3 axis,glm::vec3 radii,bool leaf) {
        const glm::vec3 reach=glm::abs(axis)*radii.y+std::max(radii.x,radii.z)+.2f;
        frame.parts.push_back({center-reach,{},center+reach,0,1,0,leaf?2u:1u,
                               inputs[3],center,0,axis,0,radii,1});
    });
    frame.world=std::make_shared<SpatialTree>(frame.parts);
    auto summaries=Summarize(frame,std::span(&body,1),{},{},{},nullptr);
    unsigned leaves=0;
    for (size_t i=0;i<frame.parts.size();++i) {
        if (frame.parts[i].kind!=2) continue;
        const auto& row=summaries->rows[frame.world->terminals[i]];
        EXPECT_EQ(row[13]&1u,1u);
        EXPECT_EQ(row[0]|row[1]|row[2],0u);
        EXPECT_GT(row[4],0u);
        EXPECT_EQ(glm::unpackHalf2x16(row[5]).y,.75f);
        ++leaves;
    }
    EXPECT_EQ(leaves,12u);
    EXPECT_EQ(summaries->rows.front()[13]&1u,1u);
    EXPECT_EQ(summaries->rows.front()[0],0u);
}

TEST(SpatialTree, ReloadInvalidatesLightRevisionsEvenWithIdenticalBounds) {
    using namespace Vixen::SVO;
    BodyInstanceGpu body{};
    SetInstanceTranslationScale(body,{0,0,0},1.f);
    Layout live{};
    live.key.recipe=7;
    live.selection={1};
    live.parts={{{-1,-1,-1},{},{1,1,1},0,1,0}};
    live.world=std::make_shared<SpatialTree>(live.parts);
    auto build=[&](const Layout& frame) {
        return Summarize(frame,std::span(&body,1),{},{},{},live.summaries ? &live : nullptr);
    };
    live.summaries=build(live);
    auto candidate=live;
    candidate.key.view.centerX+=10;
    EXPECT_EQ(build(candidate)->rows,live.summaries->rows);
    candidate.key.recipe+=1ull<<32;
    const auto changed=build(candidate);
    for (size_t i=0;i<changed->rows.size();++i) {
        EXPECT_NE(changed->rows[i][11],live.summaries->rows[i][11]);
        EXPECT_NE(changed->rows[i][12],live.summaries->rows[i][12]);
    }
    EXPECT_EQ(build(live)->rows,live.summaries->rows);
}

TEST(SpatialTree, ColdDirectoryKeepsParentWithoutEightWarmChildren) {
    Layout frame{};
    std::vector<Vixen::SVO::BodyInstanceGpu> bodies(8);
    frame.selection.resize(8);
    for (unsigned i=0;i<8;++i) {
        const glm::vec3 p(i&1 ? 1.f:-2.f,i&2 ? 1.f:-2.f,i&4 ? 1.f:-2.f);
        Vixen::SVO::SetInstanceTranslationScale(bodies[i],p+.5f,1.f);
        bodies[i].values={0,1};
        frame.parts.push_back({p,{},p+1.f,i,1,0,3});
    }
    frame.world=std::make_shared<SpatialTree>(frame.parts);
    const float radius[]={.5f};
    frame.summaries=Summarize(frame,bodies,{},{},radius,nullptr);
    ASSERT_EQ(frame.summaries->rows.front()[13]&1u,1u);
    frame.sources=std::make_shared<Publication>(frame.key,frame.parts,Blocks{},bodies,frame.selection,nullptr);
    frame.light=std::make_shared<List>();
    const Directory cold(frame,0);
    const auto count=frame.world->nodes.size();
    ASSERT_GE(count,9u);
    EXPECT_LT(cold.words-cold.nodes-Directory::footer,25*count+frame.parts.size());
    EXPECT_EQ(cold.resident,std::vector<uint32_t>{0});
    const float hits[]={3,3,0,90};
    const Directory warm(frame,0,SIZE_MAX,2,{},hits);
    EXPECT_EQ(warm.scoutCount,2u);
    EXPECT_EQ(warm.resident,(std::vector<uint32_t>{0,frame.world->terminals[2]}));
    const Directory tight(frame,0,cold.words,0,{},hits);
    EXPECT_EQ(tight.resident,cold.resident);
    const uint32_t forecast[]={6};
    const Directory turn(frame,0,SIZE_MAX,0,forecast);
    EXPECT_EQ(turn.resident,(std::vector<uint32_t>{0,frame.world->terminals[6]}));
    EXPECT_EQ(Directory(frame,0,SIZE_MAX,0,{},hits).resident,warm.resident);
    // The pinhole footprint spans the parent at this depth. A predicted
    // owner alone is not evidence that its children need warming.
    frame.key.view.focalY=100;
    frame.key.view.viewZz=1;
    frame.key.view.viewZw=10000;
    frame.camera.entries={{6,9998}};
    EXPECT_EQ(Directory(frame,0,SIZE_MAX,0,forecast).resident,cold.resident);
    frame.key.view.viewZw=5;
    frame.camera.entries={{6,3}};
    EXPECT_EQ(Directory(frame,0).resident,turn.resident);
    frame.camera.entries.clear();
    EXPECT_EQ(Directory(frame,0).resident,cold.resident);
}

TEST(DeviceBudgetTest, PoolsCompeteWithinRoundedBindingLimit) {
    using Vixen::RenderGraph::DirectoryCapacity;
    EXPECT_EQ(DirectoryCapacity(8192,8192,2048,2048,2,0),512u);
    EXPECT_EQ(DirectoryCapacity(8192,1500,0,0,2,0),256u);
    EXPECT_EQ(DirectoryCapacity(8192,8192,2048,2048,2,.25f),256u);
    EXPECT_EQ(DirectoryCapacity(8192,8192,8192,2048,2,0),0u);
}

TEST(SpatialTree, GridSurvivesRootGrowthAndCameraRebasing) {
    std::vector<Part> parts;
    for (uint32_t i=0;i<9;++i) {
        const glm::vec3 lo(2.f+float(i%2),2.f+float(i/2%2),2.f+float(i/4));
        parts.push_back({lo,{},lo+.25f,i,1,0});
    }
    const SpatialTree before(parts);
    parts.back().low+=1024.f;
    parts.back().high+=1024.f;
    const SpatialTree grown(parts);
    ASSERT_GT(grown.addresses[0].exponent,before.addresses[0].exponent);
    for (const auto& a:before.addresses) {
        if (a.owner==8 || a.grid.x<0. || a.exponent>2) continue;
        EXPECT_NE(std::ranges::find(grown.addresses,a),grown.addresses.end());
    }
    const glm::dvec3 origin(149597870700.,-6371000.,128.);
    const SpatialTree distant(parts,origin);
    for (auto& p:parts) { p.low.x-=8; p.high.x-=8; }
    const SpatialTree shifted(parts,origin+glm::dvec3(8,0,0));
    EXPECT_EQ(distant.addresses,shifted.addresses);
    for (auto i:distant.terminals) EXPECT_EQ(distant.addresses[i].key(),0u);
}

TEST(SpatialTree, CellKeyPacksSignedAxesAndNeverWraps) {
    CellAddress a{{-1,3,-5},-2};
    EXPECT_EQ(a.key(),(62ull<<57)|(524283ull<<38)|(3ull<<19)|524287ull);
    for (int axis=0;axis<3;++axis) {
        auto b=a;
        b.grid[axis]=262143;
        EXPECT_NE(b.key(),0u);
        b.grid[axis]=262144;
        EXPECT_EQ(b.key(),0u);
        b.grid[axis]=-262144;
        EXPECT_NE(b.key(),0u);
        b.grid[axis]=-262145;
        EXPECT_EQ(b.key(),0u);
    }
    a.exponent=64;
    EXPECT_EQ(a.key(),0u);
    a.exponent=-64;
    EXPECT_EQ(a.key(),0u);
}

TEST(SpatialTree, SummaryVersionsFollowKeysAcrossReorderingAndPropagate) {
    using namespace Vixen::SVO;
    BodyInstanceGpu bodies[2]{};
    const float radii[]={1.f,1.f};
    for (uint32_t i=0;i<2;++i) {
        SetInstanceTranslationScale(bodies[i],{float(i)*4,0,0},1.f);
        bodies[i].values={i,1};
    }
    auto build=[&](bool reverse,const Layout* old) {
        Layout frame{};
        frame.selection={0,0};
        frame.parts={{{-1,-1,-1},{},{1,1,1},0,1,0,3},{{3,-1,-1},{},{5,1,1},1,1,0,3}};
        if (reverse) std::swap(frame.parts[0],frame.parts[1]);
        frame.world=std::make_shared<SpatialTree>(frame.parts);
        frame.summaries=Summarize(frame,bodies,{}, {},radii,old);
        return frame;
    };
    const auto first=build(false,nullptr);
    bodies[0].material.color[0]=.75f;
    const auto next=build(true,&first);
    const auto& a=first.summaries->rows;
    const auto& b=next.summaries->rows;
    ASSERT_EQ(a.size(),3u);
    EXPECT_EQ(a[1][14]|a[1][15],0u);
    EXPECT_NE(a[0][14]|a[0][15],0u);
    EXPECT_EQ(a[1][14],b[2][14]);
    EXPECT_EQ(a[1][15],b[2][15]);
    EXPECT_EQ(a[1][11],b[2][11]);
    EXPECT_EQ(a[1][12]+1,b[2][12]);
    EXPECT_EQ(a[2],b[1]);
    for (int k=0;k<3;++k) EXPECT_EQ(a[0][k],b[0][k]);
    EXPECT_EQ(a[0][11],b[0][11]);
    EXPECT_EQ(a[0][12]+1,b[0][12]);
    EXPECT_EQ(b[0][13],1u);
    bodies[0].material.recipeFrame=1;
    const auto edited=build(true,&next);
    EXPECT_EQ(edited.summaries->rows[0][11],b[0][11]+1);
    EXPECT_EQ(edited.summaries->rows[2][0],0u);
}

TEST(SpatialTree, SolidInsetUsesTwoUlpsThenOneExtraGridStep) {
    const Branch branch{glm::vec3(65536),0,glm::vec3(65600),0};
    NodeSummary row{};
    ASSERT_TRUE(PackSolid(row,branch,{branch.low,branch.high}).valid());
    // Across this binade a float step is 1/128, or 65535/8192 grid
    // units. Two steps rounded inward give 16, plus one extra gives 17.
    for (int k=0;k<3;++k) EXPECT_EQ(row[k],17u|((65535u-17u)<<16));
    auto thin=branch;
    thin.high=thin.low+.03125f;
    EXPECT_FALSE(PackSolid(row,thin,{thin.low,thin.high}).valid());
    EXPECT_EQ(row[0]|row[1]|row[2],0u);
}

TEST(SpatialTree, ShaderDecodedSolidStaysInsideWallAndOutsideDoor) {
    using namespace Yeroket::Sdf::Kernels;
    SdfInstruction wall{},door{},subtract{};
    wall.opCode=door.opCode=uint8_t(SdfOpCode::RoundedBox);
    wall.data[0]=4; wall.data[1]=3; wall.data[2]=.5f;
    door.data[0]=1; door.data[1]=2; door.data[2]=1;
    door.data[5]=-1;
    subtract.opCode=uint8_t(SdfOpCode::Subtract);
    std::array code{wall,door,subtract};
    const auto solid=RecipeSolid(code);
    ASSERT_TRUE(solid.valid());
    for(float x:{0.f,16384.f}) {
        glm::vec3 offset(x,0,0);
        const Branch branch{offset-glm::vec3(4,3,.5f),0,offset+glm::vec3(4,3,.5f),0};
        NodeSummary row{};
        ASSERT_TRUE(PackSolid(row,branch,{solid.low+offset,solid.high+offset}).valid());
        const auto xPair=glm::unpackUnorm2x16(row[0]);
        const float left=branch.low.x+8.f*xPair.x-x, right=branch.low.x+8.f*xPair.y-x;
        // All points, including the interior, are on one side of the
        // opening. Checking corners alone would miss a hole in the middle.
        EXPECT_TRUE(right < -1.f || left > 1.f);
        for(int mask=0;mask<8;++mask) {
            glm::vec3 p;
            for(int k=0;k<3;++k) {
                const auto u=glm::unpackUnorm2x16(row[k]);
                p[k]=branch.low[k]+(branch.high[k]-branch.low[k])*u[(mask>>k)&1];
            }
            p-=offset;
            const auto outer=SdfCore_BoxRounded(p,{4,3,.5f},0);
            const auto hole=SdfCore_BoxRounded(p-glm::vec3(0,-1,0),{1,2,1},0);
            EXPECT_LT(SdfCore_Subtract(outer,hole),0.f);
            EXPECT_GT(hole,0.f);
        }
    }
    code[1].paramMask=1;
    EXPECT_FALSE(RecipeSolid(code).valid());
    code[1]=wall;
    EXPECT_FALSE(RecipeSolid(code).valid());
}

TEST(SpatialTree, AllOctantsAndAncestorStraddlersHaveOneAddress) {
    std::vector<Part> parts;
    // A stored body crosses all three planes. Each octant contains a
    // recipe and a plant part. They share the same address space.
    parts.push_back({{-4,-4,-4},{},{4,4,4},0,1,7,4});
    for (uint32_t i=0;i<8;++i) {
        const glm::vec3 a((i&1)?1.f:-2.f,(i&2)?1.f:-2.f,(i&4)?1.f:-2.f);
        parts.push_back({a,{},a+.25f,i+1,1,3,0});
        parts.push_back({a+.5f,{},a+.75f,i+1,1,4,2});
    }
    const SpatialTree tree(parts);
    const auto& nodes=tree.nodes;
    ASSERT_TRUE(nodes.front().isCell());
    EXPECT_EQ(nodes.front().childMask(),255u);
    EXPECT_EQ(nodes.front().level(),0u);
    EXPECT_EQ(nodes.front().link,nodes.size());
    ASSERT_FALSE(nodes.at(1).isCell());
    EXPECT_EQ(nodes.at(1).tag,0u);
    size_t child=2;
    for (unsigned i=0;i<8;++i) {
        ASSERT_TRUE(nodes.at(child).isCell());
        EXPECT_EQ(nodes[child].level(),1u);
        child=nodes[child].link;
    }
    EXPECT_EQ(child,nodes.size());
    std::vector<unsigned> hits(parts.size());
    for (size_t i=0;i<nodes.size();++i) {
        const auto& node=nodes[i];
        ASSERT_GT(node.next(uint32_t(i)),i);
        ASSERT_LE(node.next(uint32_t(i)),nodes.size());
        if (node.isCell()) continue;
        EXPECT_LT(node.link,parts.size());
        ++hits.at(node.tag);
        EXPECT_EQ(node.low,parts[node.tag].low);
        EXPECT_EQ(node.high,parts[node.tag].high);
    }
    for(auto n:hits) EXPECT_EQ(n,1u);
}

TEST(SpatialTree, ReuseRequiresSameAddressesAndExtents) {
    std::vector<Part> parts{Box(2),Box(3),Box(-1)};
    const SpatialTree tree(parts);
    parts[0].cut=1;
    parts[1].chunk=42;
    EXPECT_TRUE(tree.matches(parts));
    std::swap(parts[0],parts[1]);
    EXPECT_FALSE(tree.matches(parts));
    std::swap(parts[0],parts[1]);
    parts[2].low.y-=1;
    EXPECT_FALSE(tree.matches(parts));
    parts.pop_back();
    EXPECT_FALSE(tree.matches(parts));
}

// Small, deliberately independent oracle for the legacy visit order.
// Sorting each range gives the same median as selection for a total key.
std::vector<uint32_t> expectedOrder(std::span<const Part> parts) {
    std::vector<uint32_t> ids;
    for(uint32_t i=0;i<parts.size();++i) ids.push_back(i);
    auto order=[&](auto& self, auto first, auto last) -> void {
        if (last-first<2) return;
        glm::vec3 lo(FLT_MAX),hi(-FLT_MAX);
        for(auto i=first;i!=last;++i) {
            lo=glm::min(lo,parts[*i].low);
            hi=glm::max(hi,parts[*i].high);
        }
        glm::vec3 size=hi-lo;
        int axis=size.y>=size.x ? 1 : 0;
        if (size.z>size[axis]) axis=2;
        std::sort(first,last,[&](unsigned a,unsigned b) {
            auto key=[&](const Part& p){ return (p.low+p.high)[axis]; };
            float x=key(parts[a]), y=key(parts[b]);
            return x<y || (x==y && a<b);
        });
        auto mid=first+(last-first)/2;
        self(self,first,mid);
        self(self,mid,last);
    };
    order(order,ids.begin(),ids.end());
    return ids;
}

// Mirror rankedHits for a +Z ray with parallel X/Y axes. Deliberately
// overflow the four-register window, including equal-centre ties.
TEST(SpatialTree, LightingResumesInBlockerOrderWithoutDuplicates) {
    std::vector<Part> parts;
    for(int i=0;i<311;++i) {
        auto p=Box(float(i*71%39)-4);
        p.low.x+=float(i%11)-5.f;
        p.high.x+=float(i%11)-5.f;
        parts.push_back(p);
    }
    SpatialTree tree(parts);
    auto order=expectedOrder(parts);
    for(const auto& node:tree.nodes)
        if (!node.isCell()) ASSERT_EQ(order.at(node.link),node.tag);
    for(float x : {-7.f,-2.f,0.f,1.1f,4.f}) {
        auto hit=[x](const auto& b) {return b.low.x<=x && x<=b.high.x && b.high.z>=0;};
        std::vector<uint32_t> expected,actual;
        for (auto id:order) if(hit(parts[id])) expected.push_back(id);
        uint32_t after=0;
        bool more=true;
        while(more) {
            std::array<uint32_t,4> keys{UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX};
            more=false;
            for (uint32_t i=0;i<tree.nodes.size();) {
                uint32_t first=i;
                // The shader issues all four reads, then applies the
                // prefix maximum of the earlier escapes to each leaf.
                uint32_t escape=0;
                for (uint32_t j=first;j<first+4 && j<tree.nodes.size();++j) {
                    const auto& node=tree.nodes[j];
                    if (node.isCell()) {
                        if (!hit(node)) escape=std::max(escape,node.link);
                        continue;
                    }
                    if (j<escape || !hit(node)) continue;
                    uint32_t key=(node.link<<16)|node.tag;
                    if (key<after) continue;
                    more|=keys.back()!=UINT32_MAX;
                    for(size_t k=keys.size();k--;)
                        keys[k]=std::min(keys[k],std::max(k ? keys[k-1] : 0u,key));
                }
                i=std::max(first+4,escape);
            }
            for (auto key:keys) if (key!=UINT32_MAX) {
                ASSERT_GE(key,after);
                actual.push_back(key&65535u);
                after=key+1;
            }
            ASSERT_LE(actual.size(),expected.size());
        }
        EXPECT_EQ(actual,expected);
    }
}

TEST(SpatialTree, ParallelPartitionsHaveTheSameRanksAsTheSerialOracle) {
    std::vector<Part> parts;
    for(int i=0;i<4099;++i) {
        auto p=Box(float(i%29));
        p.low.x+=float(i%53);
        p.high.x+=float(i%53);
        parts.push_back(p);
    }
    const auto order=expectedOrder(parts);
    const SpatialTree tree(parts);
    std::vector<unsigned> visits(parts.size());
    for (const auto& node:tree.nodes) {
        if (node.isCell()) continue;
        ASSERT_EQ(order.at(node.link),node.tag);
        ++visits.at(node.link);
    }
    for(auto n:visits) ASSERT_EQ(n,1u);
}

TEST(SpatialTree, AncestorRejectionKeepsThinAndEyePlanePayloads) {
    std::vector<Part> parts;
    for (int z=-10;z<12;++z)
        for (int x=-10;x<=10;++x) {
            const glm::vec3 p(.37f*x,.01f*x,z*.4f);
            parts.push_back({p,{},p+glm::vec3(.0001f,.1f,.02f),uint32_t(parts.size()),1,2});
        }
    const auto list=Bin(SpatialTree(parts),camera);
    for (unsigned i=0;i<parts.size();++i) {
        const auto single=Bin(SpatialTree(std::span(&parts[i],1)),camera);
        for (size_t k=0;k+1<list.offsets.size();++k) {
            unsigned seen=0;
            for (auto j=list.offsets[k];j<list.offsets[k+1];++j) {
                const auto& e=list.entries[j];
                if ((e.part&65535u)!=i) continue;
                ++seen;
                ASSERT_LT(single.offsets[k],single.offsets[k+1]);
                const auto& expected=single.entries[single.offsets[k]];
                EXPECT_EQ(e.part,expected.part|i);
                EXPECT_EQ(e.nearDepth,expected.nearDepth);
            }
            EXPECT_EQ(seen,single.offsets[k+1]-single.offsets[k]);
        }
    }
}
}

TEST(SpatialTree, RegistrationCoversStoredRecipeAndDisplacedEarth) {
    using namespace Vixen::RenderGraph;
    using namespace Vixen::RenderGraph::DistanceBricks;
    using namespace Vixen::SVO;
    BodyInstanceGpu bodies[3]{};
    for (auto& body:bodies) SetInstanceTranslationScale(body,{4,5,6},1.f);
    bodies[0].material.providerKind=PROVIDER_STORED;
    bodies[0].material.octreeIndex=7;
    bodies[1].material.providerKind=PROVIDER_PROCEDURAL;
    bodies[1].material.recipeId=1;
    bodies[1].values={0,3};
    const float relief[]={6371000.f,-9000.f,.001f};
    bodies[2].material.providerKind=PROVIDER_PROCEDURAL;
    bodies[2].material.recipeId=11;
    RecipeBoundSpheres recipes;
    recipes[11]={{1,2,3},2};
    Atlas atlas;
    atlas.first.emplace(11,0);
    auto block=std::make_shared<Block>();
    block->low={-1,0,1};
    block->high={3,4,5};
    atlas.blocks.push_back(block);
    std::vector<Vixen::Codegen::Gpu::InstanceBound> rows;
    View view{};
    view.callCount=BuildCameraBounds(bodies,recipes,{},rows,relief);
    std::vector<uint32_t> selection,bands;
    const auto parts=Place(bodies,recipes,{},atlas,view,rows,selection,bands,relief);
    ASSERT_EQ(parts.size(),3u);
    EXPECT_EQ(parts[0].chunk,7u);
    EXPECT_EQ(parts[0].bound.kind(),RayBound::Kind::Box);
    EXPECT_EQ(parts[1].bound.kind(),RayBound::Kind::Sphere);
    EXPECT_GE(parts[1].bound.radius,6380000.f);
    EXPECT_EQ(parts[1].center,glm::vec3(4,5,6));
    EXPECT_EQ(parts[2].bound.kind(),RayBound::Kind::Sphere);
    EXPECT_EQ(parts[2].center,glm::vec3(5,7,9));
    const SpatialTree tree(parts);
    std::vector<unsigned> counts(parts.size());
    for (const auto& node:tree.nodes)
        if (!node.isCell()) ++counts.at(node.tag);
    for (auto n:counts) EXPECT_EQ(n,1u);
}

TEST(ProbeLayoutTest, LastRotationPreviouslyWrotePastTheQueue) {
    using Vixen::RenderGraph::ProbeLayout;
    constexpr auto grid = ProbeLayout::Fit(9,8,8,3);
    constexpr auto oldGroups = (512u+2)/3;
    constexpr auto probe = (oldGroups-1)*3+2;
    ASSERT_LT(probe, grid.count());
    EXPECT_EQ(probe*256, 512u*256);
    EXPECT_LT(probe*256+255, grid.slots());
    EXPECT_EQ(grid.groups(), 192u);
}

TEST(ProbeLayoutTest, PortableLimitsAndCoverage) {
    using Vixen::RenderGraph::ProbeLayout;
    for (auto grid : {ProbeLayout::Fit(64,64,64,13), ProbeLayout::Fit(64,1,1,64),
                      ProbeLayout::Fit(8,8,8,8), ProbeLayout::Fit(1,1,1,8)}) {
        EXPECT_LE(grid.x*grid.y*16, 4096u);
        EXPECT_LE(grid.slots()/64, 65535u);
        EXPECT_LE(uint64_t(grid.slots())*32, 128u<<20);
        uint32_t visited=0;
        for (uint32_t f=0; f<grid.rotation; ++f)
            for (uint32_t g=0; g<grid.groups(); ++g) {
                const auto i=g*grid.rotation+f;
                if (i>=grid.count()) continue;
                ASSERT_LT(i*256+255,grid.slots());
                ++visited;
            }
        EXPECT_EQ(visited,grid.count());
    }
}

TEST(DeviceBudgetTest, RayThroughputFeedbackAndPin) {
    using namespace Vixen::RenderGraph;
    Vixen::Settings::DeviceBudgetsRow policy{};
    policy.lighting_share = 0.5f;
    GpuChunkCost measured;
    measured.Observe(100,100,64000);
    EXPECT_EQ(ResolveRayTarget(policy,0,4000,10000,0,0,0),2000u);
    EXPECT_EQ(ResolveRayTarget(policy,0,4000,10000,measured.MeanUnitNs(),0,0),500u);
    EXPECT_EQ(ResolveRayTarget(policy,0,4000,10000,measured.MeanUnitNs(),2,500),250u);
    EXPECT_EQ(ResolveRayTarget(policy,0,4000,11000,measured.MeanUnitNs(),1,500),500u);
    EXPECT_EQ(ResolveRayTarget(policy,777,4000,10000,measured.MeanUnitNs(),2,500),777u);
}

TEST(DeviceBudgetTest, MissingFramePeriodKeepsColdDeviceEstimate) {
    using namespace Vixen::RenderGraph;
    Vixen::Settings::DeviceBudgetsRow policy{};
    policy.lighting_share = 0.5f;
    // A measured group alone cannot predict groups per frame.
    EXPECT_EQ(ResolveRayTarget(policy,0,4000,0,640,1,0),2000u);
}

TEST(DeviceBudgetTest, UploadsRespectHeapRangeAndSubmissionWindow) {
    using namespace Vixen::RenderGraph;
    Vixen::Settings::DeviceBudgetsRow policy{};
    policy.staging_share = 0.125f;
    policy.upload_share = 0.25f;
    const auto small = ResolveUploads(policy,8192,2048,256,16,2);
    const auto large = ResolveUploads(policy,16384,2048,512,16,2);
    EXPECT_EQ(small.staging,1024u);
    EXPECT_EQ(small.bytes,128u);
    EXPECT_EQ(small.commands,8u);
    EXPECT_EQ(large.bytes,2*small.bytes);
    EXPECT_EQ(large.uploads,2*small.uploads);
    EXPECT_EQ(ResolveUploads(policy,8192,64,256,16,4).bytes,64u);
    EXPECT_EQ(ResolveUploads(policy,8192,2048,256,16,4).commands,4u);
}
