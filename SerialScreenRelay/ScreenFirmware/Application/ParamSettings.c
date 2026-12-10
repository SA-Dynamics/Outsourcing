#include "ParamSettings.h"
#include "sys.h"

#define PARAM_SETTING_PASSWORD		888

void ParamSettingsHandler(void)
{
	static enum
	{
		WAIT_ENTER_PRESS
	}eStep = WAIT_ENTER_PRESS;
	
	switch (eStep)
	{
		case WAIT_ENTER_PRESS:
			// 捕获进入配置主界面的按钮按下状态
//			sys_read_vp();
			break;
	}
}