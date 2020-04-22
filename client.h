/* Copyright (c) 2019 SkyLabs d.o.o. <info@skylabs.si> */
#ifndef CLIENT_H_
#define CLIENT_H_

#include "cants.h"

void client_init(void);
void client_process_response(struct cants_msg *msg);

#endif
