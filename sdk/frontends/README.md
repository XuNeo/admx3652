# DVM 测量工作台前端

```sh
npm ci
npm run typecheck
npm test
npm run build
npm run test:browser
```

生产资产输出到 `dist/`，由 DVM Web 服务按同源路径提供；运行时不请求 CDN。Playwright 使用可用的本机 Chrome（也可通过 `CHROME_BIN` 指定）或已安装的 Playwright Chromium。`test:browser` 只验证浏览器与模拟 API；真实后端的只读历史回放测试单独运行：

```sh
node tests/live-backend.mjs "$DVM_URL" '合成双通道' /tmp/dvm-web-history-synthetic.png
```

现场操作：滚轮锚定时间轴，Shift + 滚轮锚定纵轴；普通拖动选择时间范围并可拖动区间边缘，中键、Alt 或平移模式移动视窗。冻结只停止视窗跟随；暂停才停止采集并写入尾段。历史、实时和统计都使用后端返回值，不由浏览器重采样或生成样本。“当前频点完成后停止”不发设备中止指令。

写操作在发送前将原始请求保存在当前标签页的会话存储中；回执丢失或刷新后查询原任务，且仅允许手动用原 ID 重试。认证令牌不进入会话存储或 URL，登录后使用服务端 Cookie。
