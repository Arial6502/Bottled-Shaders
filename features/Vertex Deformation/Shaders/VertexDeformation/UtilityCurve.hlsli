#	define VERTEX_DEFORMATION_CLIP PositionCS
#	define VERTEX_DEFORMATION_WORLD VertexDeformationWorldPosition
#	include "VertexDeformation/Hull.hlsli"

#	if defined(DOMAINSHADER)
[domain("tri")] VS_OUTPUT main(VertexDeformation::PatchConstants constants, float3 uvw : SV_DomainLocation, const OutputPatch<VS_OUTPUT, 3> patch) {
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	VERTEX_DEFORMATION_BLEND(PositionCS);
#		if defined(ALPHA_TEST) && (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP)) || defined(ADDITIONAL_ALPHA_MASK)
	VERTEX_DEFORMATION_BLEND(TexCoord1);
#		endif
#		if defined(ALPHA_TEST) && defined(VC) && !defined(TREE_ANIM)
	VERTEX_DEFORMATION_BLEND(Alpha);
#		endif

	vsout.PositionCS += VertexDeformation::GetBulge(patch[0].VertexDeformationCurve, patch[1].VertexDeformationCurve, patch[2].VertexDeformationCurve,
		patch[0].VertexDeformationWorldPosition, patch[1].VertexDeformationWorldPosition, patch[2].VertexDeformationWorldPosition, uvw).Clip;
#		if defined(RENDER_SHADOWMAP)
	vsout.CasterClipZW = vsout.PositionCS.zw;
#		endif
#		if defined(RENDER_SHADOWMAP) && defined(RENDER_SHADOWMAP_CLAMPED)
	vsout.PositionCS.z = max(0, vsout.PositionCS.z);
#		endif
#		if defined(ALPHA_TEST) && (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP)) || defined(ADDITIONAL_ALPHA_MASK)
	vsout.TexCoord1.xy = vsout.PositionCS.zw;
#		endif
	return vsout;
}
#	endif
