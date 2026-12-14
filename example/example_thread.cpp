/*
* Tencent is pleased to support the open source community by making Libco
available.

* Copyright (C) 2014 THL A29 Limited, a Tencent company. All rights reserved.
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
*	http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing,
* software distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*/

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <vector>

#include "co_routine.h"

using namespace co;

int loop(void*) { return 0; }
static void* routine_func(void*) {
  co_eventloop(loop, nullptr);
  return nullptr;
}
int main(int /*argc*/, char* argv[]) {
  int cnt = static_cast<int>(strtol(argv[1], nullptr, 10));

  std::vector<pthread_t> tid(cnt);
  for (int i = 0; i < cnt; i++) {
    pthread_create(&tid[i], nullptr, routine_func, nullptr);
  }
  for (;;) {
    sleep(1);
  }

  return 0;
}
