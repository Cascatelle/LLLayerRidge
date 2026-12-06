#include "/include/horizon/format.glsl"
uniform sampler2D colortex19, colortex20;
#define vxDepthTexOpaque colortex19
#define vxDepthTexTrans colortex20
#define vxModelView gbufferModelView
#define vxModelViewInv gbufferModelViewInverse
#define vxModelViewPrev gbufferPreviousModelView
#define vxProj hbProjection(gbufferProjection,1.0,max(2.0,hbRadius()))
#define vxProjInv inverse(vxProj)
#define vxProjPrev hbProjection(gbufferPreviousProjection,1.0,max(2.0,texelFetch(colortex17,ivec2(4,0),0).y))
#define vxRenderDistance int(ceil(hbRadius()/16.0))
