#ifndef MC3100_CONTROLS_H
#define MC3100_CONTROLS_H

typedef struct
{
    int forward;
    int turn;
    int fire;
} mc3100_input_t;

void MC3100_Init(void);
void MC3100_ReadInput(int playing, mc3100_input_t *input);
void MC3100_Recenter(void);

#endif
