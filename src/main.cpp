/*
 * main.cpp - 程序入口
 *
 * 仅负责创建 Application 并启动，所有业务逻辑在 Application 中实现。
 */
#include "Application.h"

int main(int argc, char** argv) {
    Application app;
    return app.Run(argc, argv);
}
