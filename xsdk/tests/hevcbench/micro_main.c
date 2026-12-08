#include <xsdk/log.h>
#include "micro.h"
int main(void)
{
	xsdk_log_write("micro: start");
	micro_run();
	xsdk_log_write("micro: done");
	return 0;
}
