/* RENDERTARGETS: 1,7,8,19,20 */
uniform sampler2D colortex1,colortex7,colortex8,depthtex0,depthtex1;
uniform mat4 gbufferModelView,gbufferModelViewInverse,gbufferProjection,gbufferProjectionInverse;
uniform vec3 cameraPosition;
#include "/include/horizon/layers.glsl"
layout(location=0) out vec4 data;
layout(location=1) out vec4 mask;
layout(location=2) out vec4 material;
layout(location=3) out float backDepth;
layout(location=4) out float frontDepth;
float hbPair(float a,float b) { return dot(floor(clamp(vec2(a,b),0.0,1.0)*255.0),vec2(1,256))/65535.0; }
void main() {
    ivec2 p=ivec2(gl_FragCoord.xy);
    data=texelFetch(colortex1,p,0); mask=texelFetch(colortex7,p,0); material=texelFetch(colortex8,p,0);
    backDepth=frontDepth=1.0;
    vec4 bed,front;
    hbVisibleLayers(p,bed,front);
    if (bed.w>0.0) {
        backDepth=frontDepth=hbDepth(bed.w,hbRadius());
        vec3 n=mat3(gbufferModelView)*hbWorldNormal(bed.y);
        n/=dot(abs(n),vec3(1));
        vec2 enc=(n.z<=0.0 ? (1.0-abs(n.yx))*mix(vec2(-1.0),vec2(1.0),greaterThanEqual(n.xy,vec2(0.0))) : n.xy)*0.5+0.5;
        uint word=uint(bed.z), id=word&255u;
        vec3 color=hbRgb(bed.x)*pow(1.0-0.58*float((word>>8)&255u)/255.0,1.0/2.2);
        vec2 light=min(hbLight(bed.y)*1.05,vec2(1));
        data=vec4(hbPair(color.r,enc.x),hbPair(color.g,enc.y),hbPair(color.b,light.x),hbPair(light.y,0.65));
        material.b=id==5u ? 1.0 : id==80u ? 0.5 : 0.0;
        material.a=hbEmissive(id) ? 0.5 : 0.0;
        mask.a=0.0;
    }
    if(front.w>0.0) frontDepth=hbDepth(front.w,hbRadius());
}
