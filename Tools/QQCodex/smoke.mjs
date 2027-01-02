import { ask } from './codex.mjs';
const result = await ask([
  {role:'user',content:'我的测试代号是蓝鲸。'},
  {role:'assistant',content:'记住了。'},
  {role:'user',content:'测试代号是什么？只回答这两个字。'}
]);
if (!result.includes('蓝鲸')) throw new Error('Unexpected check result');
console.log('Codex OK / Chinese text and multi-turn context');
