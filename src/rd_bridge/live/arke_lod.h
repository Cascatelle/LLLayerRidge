#ifndef ARKE_LOD_H
#define ARKE_LOD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ARKE_LOD_VERSION 1u

#define ARKE_LOD_STATUS_REGISTERED 1u
#define ARKE_LOD_STATUS_CONSUMED 2u

#define ARKE_LOD_FACE_DOWN 0u
#define ARKE_LOD_FACE_UP 1u
#define ARKE_LOD_FACE_NORTH 2u
#define ARKE_LOD_FACE_SOUTH 3u
#define ARKE_LOD_FACE_WEST 4u
#define ARKE_LOD_FACE_EAST 5u

struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

typedef struct ArkeLodTarget {
	struct ID3D12Resource* resource;
	uint64_t view;
} ArkeLodTarget;

typedef struct ArkeLodFrame {
	uint32_t size;
	uint32_t width;
	uint32_t height;
	int32_t dimension;
	uint64_t serial;
	double camera[3];
	double previousCamera[3];
	float view[16];
	float projection[16];
	float previousView[16];
	float previousProjection[16];
	float nearPlane;
	float farPlane;
	struct ID3D12Resource* jitter;
	uint64_t jitterView;
	ArkeLodTarget opaqueSurface;
	ArkeLodTarget opaqueDepth;
	ArkeLodTarget translucentSurface;
	ArkeLodTarget translucentDepth;
	struct ID3D12Resource* sceneDepth;
	uint64_t sceneDepthView;
	uint32_t sceneWidth;
	uint32_t sceneHeight;
} ArkeLodFrame;

typedef struct ArkeLodProvider {
	uint32_t size;
	uint32_t version;
	void* user;
	float (*radius)(void* user);
	void (*record)(void* user, struct ID3D12GraphicsCommandList* list, ArkeLodFrame const* frame);
} ArkeLodProvider;

typedef struct ArkeLodBlock {
	char const* name;
	uint32_t key;
} ArkeLodBlock;

typedef uint32_t (*PFN_ArkeLodRegister)(ArkeLodProvider const* provider);
typedef void (*PFN_ArkeLodUnregister)(void* user);
typedef void (*PFN_ArkeLodDefineBlocks)(ArkeLodBlock const* blocks, uint32_t count);
typedef uint32_t (*PFN_ArkeLodStatus)(void);

#ifdef __cplusplus
}
#endif

#endif
