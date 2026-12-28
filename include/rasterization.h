#ifndef RASTERIZATION
#define RASTERIZATION

typedef struct Vectex Vectex;
typedef struct PixelCord PixelCord;
typedef struct Camera Camera;

void* rasterization_worker(void* args);
bool is_vectex_visible(Vectex point,PixelCord* pxcord_p,const Camera* cam);

#endif