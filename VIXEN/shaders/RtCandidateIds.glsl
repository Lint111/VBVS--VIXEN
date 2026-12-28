#ifndef RT_CANDIDATE_IDS_GLSL
#define RT_CANDIDATE_IDS_GLSL

// The including shader enables GL_EXT_ray_query.
// The two numbers BodyOctreeSceneNode::CollectRtQueryInstances stores per TLAS instance: the body
// instance, and the first proxy box of its shape (kept in the binding-table offset, which selects
// no shader here because only ray queries use this TLAS).
void rtCandidateIds(rayQueryEXT rq, out uint instanceIdx, out uint proxyBase) {
    instanceIdx = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false));
    proxyBase = rayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetEXT(rq, false);
}

#endif // RT_CANDIDATE_IDS_GLSL
