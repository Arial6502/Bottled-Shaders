// Hull shader for a vertex output that holds a VertexDeformation::CurvePoint as VertexDeformationCurve.
// Define VERTEX_DEFORMATION_CLIP and VERTEX_DEFORMATION_WORLD as its clip-space and world-space position members.
#if defined(HULLSHADER) && defined(VERTEX_DEFORMATION_CURVE)
VertexDeformation::PatchConstants PatchConstant(InputPatch<VS_OUTPUT, 3> patch)
{
	return VertexDeformation::GetPatchConstants(patch[0].VertexDeformationCurve, patch[1].VertexDeformationCurve, patch[2].VertexDeformationCurve,
		patch[0].VERTEX_DEFORMATION_CLIP, patch[1].VERTEX_DEFORMATION_CLIP, patch[2].VERTEX_DEFORMATION_CLIP,
		patch[0].VERTEX_DEFORMATION_WORLD.xyz, patch[1].VERTEX_DEFORMATION_WORLD.xyz, patch[2].VERTEX_DEFORMATION_WORLD.xyz);
}

// clang-format off
[domain("tri")]
[partitioning("integer")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(3)]
[patchconstantfunc("PatchConstant")]
VS_OUTPUT main(InputPatch<VS_OUTPUT, 3> patch, uint id : SV_OutputControlPointID)
{
	return patch[id];
}
// clang-format on
#endif
