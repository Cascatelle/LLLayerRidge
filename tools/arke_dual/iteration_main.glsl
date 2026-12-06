uniform mat4 gbufferProjection,gbufferProjectionInverse;
#include "/include/horizon/layers.glsl"
#ifdef HB_TRANSLUCENT
/* RENDERTARGETS: 3,4,5 */
#else
/* RENDERTARGETS: 0,1,2,19,20 */
layout(location=3) out float hbBackDepth;
layout(location=4) out float hbFrontDepth;
#endif
void main() {
    ivec2 p=ivec2(gl_FragCoord.xy);
    vec4 bed,front;
    hbVisibleLayers(p,bed,front);
#ifdef HB_TRANSLUCENT
    framebuffer_gtransData=texelFetch(colortex3,p,0);
    framebuffer_gtransNormal=texelFetch(colortex4,p,0);
    framebuffer_gwater=texelFetch(colortex5,p,0);
    if(front.w<=0.0) return;
    uint word=uint(front.z);
    VoxyFragmentParameters v;
    v.sampledColour=vec4(hbRgb(front.x),float((word>>8)&255u)/255.0);
    v.tinting=vec4(1);
    v.customId=(word & (2u<<16u))!=0u ? 6000.0 : 0.0;
    v.normal=hbWorldNormal(front.y);
    v.lightMap=(hbLight(front.y)*15.0+0.5)/16.0;
    v.position=hbViewPosition(p,front.w);
    v.thickness=max(0.0,(bed.w>0.0 ? bed.w : hbRadius())-front.w)/max(-normalize(v.position).z,0.0001);
#else
    framebuffer_albedo=texelFetch(colortex0,p,0);
    framebuffer_gsoildData=texelFetch(colortex1,p,0);
    framebuffer_gsoildNormal=texelFetch(colortex2,p,0);
    hbBackDepth=bed.w>0.0 ? hbDepth(bed.w,hbRadius()) : 1.0;
    hbFrontDepth=front.w>0.0 ? hbDepth(front.w,hbRadius()) : hbBackDepth;
    if(bed.w<=0.0) return;
    uint word=uint(bed.z), id=word&255u;
    VoxyFragmentParameters v;
    v.sampledColour=vec4(hbRgb(bed.x)*pow(1.0-0.58*float((word>>8u)&255u)/255.0,1.0/2.2),1.0);
    v.tinting=vec4(1);
    int kind=hbSemantic(id);
    v.customId=kind==HB_LEAF ? 4.0 : kind==HB_PLANT ? 7001.0 : hbEmissive(id) ? 2.0 : 0.0;
    v.normal=hbWorldNormal(bed.y);
    v.lightMap=(hbLight(bed.y)*15.0+0.5)/16.0;
    v.position=hbViewPosition(p,bed.w);
    v.thickness=0.0;
#endif
    voxy_emitFragment(v);
}
