# 归档：README 中 M1.1 的思考题与常见报错

> 从 README 移出（2026-12-20）。M1.1 已在 `M1.1_SpscQueue讲解.md` / `M1.1_MPMC讲解.md` 中完整讲解，
> 这里保留当时放在 README 里的自测题与排错表，供复习。

## 思考题（实现前先想清楚，面试会问）

1. 为什么 `Capacity` 必须是 2 的幂？如果允许任意容量、用 `%` 取模，会付出什么代价？
2. 两个游标如果放在相邻内存会怎样？你打算怎么验证「确实发生了 false sharing」——用什么工具、看哪个指标？
3. `head`/`tail` 之间的读写该用哪个 `memory_order`？为什么 producer 的 store 用 `release`、consumer 的 load 用 `acquire` 就够了？什么情况下**必须**用 `seq_cst`？
4. 为什么 `size()` 在并发下只能是近似值？如果要求精确，要付什么代价？
5. 队列析构时，缓冲区里还没被 pop 走的元素由谁析构？如果不管会怎样（用 `std::string` 试一次就知道）。
6. 游标用什么类型？`uint32_t` 在什么情况下会溢出？溢出后队列会出什么错？

## 常见报错

| 现象 | 原因 |
|---|---|
| `static assertion failed: Capacity 必须是 2 的幂` | 模板参数传了非 2 的幂 |
| 测试卡住不动 | 生产者/消费者自旋死等；先看是不是满/空判定写反了 |
| `double free` / `use-after-free` | 元素析构管了两遍：`push` 时没转移所有权，或 `pop` 时没销毁 |
| TSan 报 race 在 `size()` | `size()` 读了非原子变量，要用原子加载 |
