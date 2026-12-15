/**
 * @file    app_factory_svc.c
 * @brief   工厂测试服务注册表 —— FCTY 协议访问具体实现的唯一接缝
 */

#include "app_factory_svc.h"

static const app_factory_svc_ops_t *volatile s_ops;

void app_factory_svc_register(const app_factory_svc_ops_t *ops)
{
    s_ops = ops;
}

const app_factory_svc_ops_t *app_factory_svc_get(void)
{
    return s_ops;
}
