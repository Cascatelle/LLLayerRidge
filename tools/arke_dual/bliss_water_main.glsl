uniform sampler2D colortex2,colortex7;
uniform float sunElevation;
uniform vec3 sunPosition;
#include "/include/horizon/layers.glsl"
void main() {
    ivec2 p=ivec2(gl_FragCoord.xy);
    vec4 base=texelFetch(colortex2,p,0), oldMask=texelFetch(colortex7,p,0);
    vec4 bed,front;
    hbVisibleLayers(p,bed,front);
    if(front.w<=0.0) { gl_FragData[0]=base; gl_FragData[1]=oldMask; return; }
    pos=vec4(hbViewPosition(p,front.w),1);
    uint word=uint(front.z);
    isWater=int((word>>17)&1u);
    gcolor=vec4(hbRgb(front.x),float((word>>8)&255u)/255.0);
    normals_and_materials=vec4(hbWorldNormal(front.y),0);
    lightmapCoords=hbLight(front.y);
    lightCol=vec4(texelFetch(colortex4,ivec2(6,37),0).rgb,sunElevation>0.00001 ? 1.0 : -1.0);
    averageSkyCol_Clouds=texelFetch(colortex4,ivec2(0,37),0).rgb;
    averageSkyCol=texelFetch(colortex4,ivec2(1,37),0).rgb/30.0*Sky_Brightness;
    WsunVec=lightCol.a*normalize(mat3(gbufferModelViewInverse)*sunPosition);
    WsunVec2=lightCol.a*normalize(sunPosition);
    hbShadeWater();
    vec4 shaded=gl_FragData[0];
    gl_FragData[0]=vec4(base.rgb+(1.0-base.a)*shaded.a*shaded.rgb,base.a+(1.0-base.a)*shaded.a);
}
