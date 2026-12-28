#ifndef RENDERER
#define RENDERER
#include <stdint.h>
#include <stdio.h>
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <math.h>
#include <stdatomic.h>
#include <pthread.h>

typedef struct Camera{
double x; // starting positions
double y;
double z;

double x_end;
double y_end;
double z_end;  // far plane distance
double focal_l; // focal length, derived from screen_hieght and v_fov
const double v_fov; // vertical fov (rad), constant input
double h_fov; // horizontal fov (rad), derived from aspect ratio
} Camera;



typedef struct Vectex
{
double x;
double y;
double z;
float  u;
float  v;
uint32_t colour;

} Vectex;



typedef struct Object
{
    Vectex*   vertices;
    uint64_t  len_of_vertices;
    uint64_t* connectors_sequence;
    uint64_t  len_of_connectors;
    uint32_t* texture;
    size_t    texture_width;
    size_t    texture_height;

} Object;






typedef struct PixelCord{
int32_t px;
int32_t py;
float z;
bool is_visible;
float  u;
float  v;
uint32_t colour;
} PixelCord;







typedef enum Movement{
    MOV_RIGHT,
    MOV_LEFT,
    MOV_DOWN,
    MOV_UP,
    MOV_FORWARD,
    MOV_BACKWARD,
} Movement;




extern int32_t screen_width;
extern int32_t screen_hieght;
extern _Atomic size_t triangle_tracker;
extern uint64_t* connector_pool;
extern size_t connector_pool_len;
extern uint64_t* obj_end_idx;   // per object: one past its last index in connector_pool




void render_init(Object* objs,uint64_t len,int32_t win_w,int32_t win_h);

// Re-point the renderer at the caller's object array after it has been grown,
// reallocated or replaced. The renderer never grows, copies or frees it.
// Also rebuilds the connector pool, so call it after changing any object's
// connectors too.
void set_objects(Object* objs,uint64_t len);
bool render();
void renderer_resize(int32_t win_w,int32_t win_h);
void move_camera(double unit,Movement direction);
// pointer to the renderer's own camera: no copy per call. const, so only
// move_camera() changes it. stays valid for the whole program.
const Camera* get_camera_pos();
void* get_frame_buffer();
Object* get_current_object(size_t index);
size_t get_objects_len();


#endif
