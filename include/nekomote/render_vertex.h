#pragma once

/* Shared value type. XY is in model pixels with Y down. UV uses a top-left
 * normalized origin. Supply all four straight RGBA components explicitly. */
typedef struct
{
    float x, y, u, v;
    float color[4];
} nekomote_vertex;
