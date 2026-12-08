/*
  Simple DirectMedia Layer
  Copyright (C) 1997-2023 Sam Lantinga <slouken@libsdl.org>

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/
#include "../../SDL_internal.h"

#if SDL_TIMER_AMIGAOS3

#include <proto/exec.h>
#include <proto/timer.h>
#include <exec/ports.h>
#include <devices/timer.h>

#include "SDL_timer.h"
#include "SDL_os3timer_c.h"
#include "../SDL_timer_c.h"   /* SDL_TicksInit/SDL_TicksQuit prototypes */

/* The proto/timer.h inline stubs require this exact global symbol */
struct Device *TimerBase = NULL;

/* Shared timer requests used by SDL_syssem.c for semaphore timeouts */
struct timerequest *timerReq[2] = { NULL, NULL };

/* EClock start value and frequency for SDL_GetTicks64 */
static struct EClockVal startClock;
static ULONG eclockFreq = 1;

static SDL_bool started = SDL_FALSE;

/* Reply port for the two shared requests. They never do any I/O themselves,
   they only lend their io_Device/io_Unit to SDL_Delay() and the semaphore
   timeouts (which reply to ports of their own), so this port needs no signal
   bit: PA_IGNORE, no owning task. A CreateMsgPort() port would take a signal
   bit from whichever task called SDL_TicksInit() (possibly a secondary
   thread, via a first SDL_GetTicks64()), and SDL_TicksQuit() in the main
   task would then free a bit it never allocated. */
static struct MsgPort timerPort;

static void OS3_InitTimerPort(void)
{
    SDL_memset(&timerPort, 0, sizeof(timerPort));
    timerPort.mp_Node.ln_Type = NT_MSGPORT;
    timerPort.mp_Flags        = PA_IGNORE;
    timerPort.mp_SigTask      = NULL;
    timerPort.mp_MsgList.lh_Head     = (struct Node *)&timerPort.mp_MsgList.lh_Tail;
    timerPort.mp_MsgList.lh_Tail     = NULL;
    timerPort.mp_MsgList.lh_TailPred = (struct Node *)&timerPort.mp_MsgList.lh_Head;
}

static SDL_bool OS3_OpenTimerReq(int index, ULONG unit)
{
    timerReq[index] = (struct timerequest *)
        CreateIORequest(&timerPort, sizeof(struct timerequest));
    if (!timerReq[index]) return SDL_FALSE;

    if (OpenDevice((CONST_STRPTR)TIMERNAME, unit, (struct IORequest *)timerReq[index], 0) != 0) {
        DeleteIORequest((struct IORequest *)timerReq[index]);
        timerReq[index] = NULL;
        return SDL_FALSE;
    }

    return SDL_TRUE;
}

void SDL_TicksInit(void)
{
    if (started) return;

    OS3_InitTimerPort();

    if (!OS3_OpenTimerReq(0, UNIT_VBLANK) ||
        !OS3_OpenTimerReq(1, UNIT_MICROHZ)) {
        SDL_SetError("Could not open timer.device");
        SDL_TicksQuit(); /* free whatever did open, so a retry doesn't leak */
        return;
    }

    // Assign the global TimerBase so proto/timer.h macros function correctly
    TimerBase = (struct Device *)timerReq[0]->tr_node.io_Device;

    /* Capture start time using EClock for high-resolution GetTicks64 */
    eclockFreq = ReadEClock(&startClock);
    if (!eclockFreq) eclockFreq = 1;

    started = SDL_TRUE;
}

void SDL_TicksQuit(void)
{
    int i;

    for (i = 1; i >= 0; i--) {
        if (timerReq[i]) {
            CloseDevice((struct IORequest *)timerReq[i]);
            DeleteIORequest((struct IORequest *)timerReq[i]);
            timerReq[i] = NULL;
        }
    }

    TimerBase = NULL;
    started = SDL_FALSE;
}

static Uint64 EClockToU64(const struct EClockVal *ev)
{
    return ((Uint64)ev->ev_hi << 32) | (Uint64)ev->ev_lo;
}

Uint64 SDL_GetTicks64(void)
{
    struct EClockVal now;
    Uint64 delta;

    if (!started) SDL_TicksInit();
    if (!started) return 0;  /* timer.device unavailable: no TimerBase */

    ReadEClock(&now);
    delta = EClockToU64(&now) - EClockToU64(&startClock);

    return (delta * 1000ULL) / (Uint64)eclockFreq;
}

Uint64 SDL_GetPerformanceCounter(void)
{
    struct EClockVal now;

    if (!started) SDL_TicksInit();
    if (!started) return 0;  /* timer.device unavailable: no TimerBase */

    ReadEClock(&now);

    return EClockToU64(&now);
}

Uint64 SDL_GetPerformanceFrequency(void)
{
    if (!started) SDL_TicksInit();

    return (Uint64)eclockFreq;
}

/* Slow path, only used if timer.device couldn't be opened by SDL_TicksInit()
   (or SDL_Delay is called after SDL_Quit), so there is no shared request. */
static void OS3_SlowDelay(Uint32 ms)
{
    struct MsgPort     *port;
    struct timerequest *req;

    port = CreateMsgPort();
    if (!port) return;

    req = (struct timerequest *)CreateIORequest(port, sizeof(*req));
    if (req) {
        if (OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_MICROHZ, (struct IORequest *)req, 0) == 0) {
            req->tr_node.io_Command  = TR_ADDREQUEST;
            req->tr_time.tv_secs     = ms / 1000;
            req->tr_time.tv_micro    = (ms % 1000) * 1000;
            DoIO((struct IORequest *)req);
            CloseDevice((struct IORequest *)req);
        }
        DeleteIORequest((struct IORequest *)req);
    }
    DeleteMsgPort(port);
}

void SDL_Delay(Uint32 ms)
{
    struct MsgPort     port;
    struct timerequest req;
    BYTE               sigBit;

    if (ms == 0) return;

    /* Fast path: borrow the device/unit of the UNIT_MICROHZ request opened once
       in SDL_TicksInit(), with a reply port and signal bit private to the
       calling task. Nothing is opened or allocated beyond one signal bit, and
       it is safe to call from any SDL thread (same scheme as mywaitinit() in
       SDL_syssem.c). */
    if (!timerReq[1] || (sigBit = AllocSignal(-1)) == -1) {
        OS3_SlowDelay(ms);
        return;
    }

    port.mp_Node.ln_Type        = NT_MSGPORT;
    port.mp_Node.ln_Pri         = 0;
    port.mp_Node.ln_Name        = NULL;
    port.mp_Flags               = PA_SIGNAL;
    port.mp_SigBit              = (UBYTE)sigBit;
    port.mp_SigTask             = FindTask(NULL);
    port.mp_MsgList.lh_Head     = (struct Node *)&port.mp_MsgList.lh_Tail;
    port.mp_MsgList.lh_Tail     = NULL;
    port.mp_MsgList.lh_TailPred = (struct Node *)&port.mp_MsgList.lh_Head;

    req.tr_node.io_Message.mn_Node.ln_Type = NT_REPLYMSG;
    req.tr_node.io_Message.mn_ReplyPort    = &port;
    req.tr_node.io_Message.mn_Length       = sizeof(req);
    req.tr_node.io_Device                  = timerReq[1]->tr_node.io_Device;
    req.tr_node.io_Unit                    = timerReq[1]->tr_node.io_Unit;
    req.tr_node.io_Command                 = TR_ADDREQUEST;
    req.tr_node.io_Flags                   = 0;
    req.tr_time.tv_secs                    = ms / 1000;
    req.tr_time.tv_micro                   = (ms % 1000) * 1000;

    DoIO((struct IORequest *)&req);

    FreeSignal(sigBit);
}

#endif /* SDL_TIMER_AMIGAOS3 */


