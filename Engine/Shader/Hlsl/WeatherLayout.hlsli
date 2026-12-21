#ifndef CUE_WEATHER_LAYOUT
#define CUE_WEATHER_LAYOUT

// CPU の領域確保・Dispatch と GPU の添字計算で同じ寸法を使用する
#define CUE_WEATHER_SKY_SIDE 64
#define CUE_WEATHER_FOG_WIDTH 64
#define CUE_WEATHER_FOG_HEIGHT 36
#define CUE_WEATHER_FOG_DEPTH 32
#define CUE_WEATHER_GROUP_SIDE 8
#define CUE_WEATHER_WAVE_SIDE 64

// 低品質は各軸を半分に間引く。端の列を落とさないよう奇数を切り上げる
#define CUE_WEATHER_GRID(size, quality) ((quality) == 0 ? ((size) + 1u) / 2u : (size))

#endif
