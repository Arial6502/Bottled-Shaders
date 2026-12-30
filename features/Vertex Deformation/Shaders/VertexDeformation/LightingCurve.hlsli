#	define VERTEX_DEFORMATION_CLIP Position
#	define VERTEX_DEFORMATION_WORLD WorldPosition
#	include "VertexDeformation/Hull.hlsli"

#	if defined(DOMAINSHADER)
[domain("tri")] VS_OUTPUT main(VertexDeformation::PatchConstants constants, float3 uvw : SV_DomainLocation, const OutputPatch<VS_OUTPUT, 3> patch) {
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	VERTEX_DEFORMATION_BLEND(Position);
	VERTEX_DEFORMATION_BLEND(TexCoord0);
	VERTEX_DEFORMATION_BLEND(TBN0);
	VERTEX_DEFORMATION_BLEND(TBN1);
	VERTEX_DEFORMATION_BLEND(TBN2);
#		if defined(EYE)
	VERTEX_DEFORMATION_BLEND(EyeNormal);
#		endif
	// Keep this blend's mad sequence independent of the precise curve calculation.
	precise float4 interpolatedWorldPosition = mad(uvw.z, patch[2].WorldPosition, mad(uvw.x, patch[0].WorldPosition, uvw.y * patch[1].WorldPosition));
	vsout.WorldPosition = interpolatedWorldPosition;
	VERTEX_DEFORMATION_BLEND(PreviousWorldPosition);
	VERTEX_DEFORMATION_BLEND(Color);
	VERTEX_DEFORMATION_BLEND(FogParam);
	VERTEX_DEFORMATION_BLEND(ModelPosition);
#		if defined(FUR_SHELLS)
	vsout.FurShell = patch[0].FurShell;
	VERTEX_DEFORMATION_BLEND(FurRoot);
#		endif
	VERTEX_DEFORMATION_BLEND(VertexDeformationContact);

	VertexDeformation::Bulge bulge = VertexDeformation::GetBulge(patch[0].VertexDeformationCurve, patch[1].VertexDeformationCurve, patch[2].VertexDeformationCurve,
		patch[0].WorldPosition.xyz, patch[1].WorldPosition.xyz, patch[2].WorldPosition.xyz, uvw);
	vsout.Position += bulge.Clip;
	vsout.WorldPosition.xyz += bulge.World;
#		if defined(FUR_SHELLS)
	vsout.FurRoot += bulge.Clip;
#		endif
	vsout.PreviousWorldPosition.xyz += VertexDeformation::GetPreviousBulge(patch[0].VertexDeformationCurve, patch[1].VertexDeformationCurve, patch[2].VertexDeformationCurve,
		patch[0].PreviousWorldPosition.xyz, patch[1].PreviousWorldPosition.xyz, patch[2].PreviousWorldPosition.xyz, uvw);
	return vsout;
}
#	endif
