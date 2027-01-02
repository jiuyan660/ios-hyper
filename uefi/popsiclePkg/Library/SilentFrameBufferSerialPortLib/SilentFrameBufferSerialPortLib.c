/*
 * SilentFrameBufferSerialPortLib (ios-hyper): the debug log's text goes nowhere. Silicium's FrameBufferSerialPortLib draws
 * it on the screen; until 2027-01 this one did the same work off the screen, which cost time at every start.
 */
#include <Library/ArmLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>

#include "FrameBuffer.h"

UINTN
EFIAPI
SerialPortWrite (
  IN UINT8 *Buffer,
  IN UINTN  NumberOfBytes)
{
  // Nobody sees this text: nothing is drawn and no cache is flushed (it was the whole 43 MB region, for every message).
  // Only the short pause of each line stays (PcdFrameBufferDelay).
  for (UINTN i = 0; i < NumberOfBytes; i++) {
    if (Buffer[i] == '\n') {
      MicroSecondDelay (FB_DELAY_US);
    }
  }

  return NumberOfBytes;
}

UINTN
EFIAPI
SerialPortRead (
  OUT UINT8 *Buffer,
  IN  UINTN  NumberOfBytes)
{
  return 0;
}

BOOLEAN
EFIAPI
SerialPortPoll ()
{
  return FALSE;
}

EFI_STATUS
EFIAPI
SerialPortSetControl (IN UINT32 Control)
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
SerialPortGetControl (OUT UINT32 *Control)
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64             *BaudRate,
  IN OUT UINT32             *ReceiveFifoDepth,
  IN OUT UINT32             *Timeout,
  IN OUT EFI_PARITY_TYPE    *Parity,
  IN OUT UINT8              *DataBits,
  IN OUT EFI_STOP_BITS_TYPE *StopBits)
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
SerialPortInitialize ()
{
  return EFI_SUCCESS;
}
