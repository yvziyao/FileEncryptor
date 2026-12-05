// app_version.h - 版本号的唯一来源。
//
// 谁在用：
//   update_check.h 里的 FE_APP_VERSION（界面显示 / 检查更新对话框）
//   version.rc     -> GUI exe 的 VS_VERSION_INFO（资源管理器「属性→详细信息」）
//   setup.rc       -> 安装程序的 VS_VERSION_INFO
//   setup.cpp      -> 卸载项 DisplayVersion
//   msix/AppxManifest.xml -> 手动同步（商店要求四段式、末位为 0）
//   index.html     -> 手动同步（网页下载链接用的 tag）
//
// 发版时只改这一个文件的 4 个数字，然后同步上面两处「手动同步」。
#pragma once

#define FE_VER_MAJOR 1
#define FE_VER_MINOR 0
#define FE_VER_PATCH 6
#define FE_VER_BUILD 0

// 字符串形式（"1.0.6"）
#define FE_VER_STR  "1.0.6"
#define FE_VER_WSTR L"1.0.6"
