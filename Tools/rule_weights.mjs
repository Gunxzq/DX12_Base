#!/usr/bin/env node
/**
 * rule_weights.mjs —— 规则权重工具（关键词 = key，权重 = 优先级，违规即重算）
 *
 * 用法：
 *   node Tools/rule_weights.mjs list                    按权重列出全部规则
 *   node Tools/rule_weights.mjs match "任务关键词..." [topN]  按关键词命中 + 权重排序（开工前自检用）
 *   node Tools/rule_weights.mjs violate <id>            记一次违规并按公式重算权重
 *
 * 权重公式（见 .atomcode/rules.json 的 scoring）：
 *   weight = min(maxWeight, base + violations*violationStep + (最近一次违规在 recentDays 之内 ? recentBonus : 0))
 *   排序：score = weight + hitBonus * 命中关键词数
 */
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const RULES_PATH = path.resolve(__dirname, '..', '.atomcode', 'rules.json');

function load() {
  return JSON.parse(fs.readFileSync(RULES_PATH, 'utf8'));
}
function save(db) {
  db.updated = new Date().toISOString().slice(0, 10);
  fs.writeFileSync(RULES_PATH, JSON.stringify(db, null, 2) + '\n', 'utf8');
}
function today() {
  return new Date().toISOString().slice(0, 10);
}
function daysBetween(a, b) {
  if (!a) return Infinity;
  const t = Date.parse(a);
  if (Number.isNaN(t)) return Infinity;
  return Math.abs(Date.parse(b) - t) / 86400000;
}
function recompute(db, rule) {
  const s = db.scoring;
  const recent = daysBetween(rule.lastViolated, today()) <= (s.recentDays ?? 7);
  const w = s.base + (rule.violations || 0) * s.violationStep + (recent ? s.recentBonus : 0);
  return Math.min(s.maxWeight ?? 100, w);
}

// 着色器域提权（用户 2026-12-04 定案）：着色器/PSO 的隐式错误在多次 bugfix 里最耗时，
// 因此凡命中着色器相关关键词的规则，优先级再抬一档（默认 +25，2026-12-04 提权：本次漏查着色器导致材质行号一直没对上）。
const SHADER_HINTS = ['着色器', 'shader', 'hlsl', 'pso', 'cbuffer', 'register(', 'cullmode', 'depthfunc',
                      'sv_target', 'row_major', '输入布局', '根签名', '采样器'];
function isShaderRule(rule) {
  const hay = (String(rule.title || '') + ' ' + (rule.keywords || []).join(' ')).toLowerCase();
  return SHADER_HINTS.some((h) => hay.includes(h.toLowerCase()));
}
function effectiveWeight(rule) {
  // 固定最高优先级（用户 2026-12-04 定案）：本体系约定 **小值 = 大权重**，
  //   因此 fixed 规则的 weight 固定为 0（最小数值 = 最高优先级），且不参与违规重算 / 领域提权。
  if (rule.fixed)
    return { weight: 0, boost: 0, fixed: true };
  const boost = isShaderRule(rule) ? 25 : 0;
  return { weight: rule.weight + boost, boost, fixed: false };
}

function cmdList(db) {
  const rows = [...db.rules]
                     .map((r) => ({ rule: r, eff: effectiveWeight(r) }))
                     // 固定最高优先级置顶（不参与权重比较）
                     .sort((a, b) => (b.eff.fixed ? 1 : 0) - (a.eff.fixed ? 1 : 0) || b.eff.weight - a.eff.weight);
  console.log('权重  违规  规则  标题（着色器域 +15 已计入；weight=0 且标 [固定最高优先级] 者永不参与重算）');
  for (const { rule: r, eff } of rows) {
    const tag = eff.boost ? ` [+${eff.boost} 着色器域]` : '';
    console.log(`${String(eff.weight).padStart(4)}  ${String(r.violations).padStart(3)}   #${String(r.id).padStart(2)}   ${r.title}${tag}`);
  }
}

function cmdMatch(db, text, topN) {
  const s = db.scoring;
  const lower = (text || '').toLowerCase();
  // 召回优先（2026-12-04）：除"关键词包含于输入"外，输入分词后**反向包含**也算命中
  //   （避免"G-buffer 没写入"匹配不到关键词"G-buffer 不写入"这种一字之差的情况）
  const tokens = lower.split(/[\s,，、；;|/\\()（）:：]+/).filter((t) => t.length >= 2);
  const hits = [];
  for (const r of db.rules) {
    const hay = `${r.title || ''} ${(r.keywords || []).join(' ')}`.toLowerCase();
    const matched = new Set();
    for (const k of r.keywords || []) {
      const kk = String(k).toLowerCase();
      if (lower.includes(kk)) {
        matched.add(k);
        continue;
      }
      if (tokens.some((t) => kk.includes(t) || t.includes(kk)))
        matched.add(k);
    }
    for (const t of tokens) {
      if (hay.includes(t))
        matched.add(t);
    }
    if (matched.size === 0) continue;
    const list = [...matched];
    hits.push({ rule: r, matched: list, score: effectiveWeight(r).weight + (s.hitBonus ?? 5) * list.length });
  }
  hits.sort((a, b) => b.score - a.score);
  // P0 固定最高优先级：不论关键词是否命中，永远置顶（"改动前必须先确认具体行动"）
  for (const r of db.rules) {
    if (!r.fixed)
      continue;
    if (!hits.some((h) => h.rule.id === r.id))
      hits.unshift({ rule: r, matched: ['(P0 常驻)'], score: Number.MAX_SAFE_INTEGER });
  }
  if (hits.length === 0) {
    console.log('[rule_weights] 无命中：本次任务未匹配到任何规则关键词（仍建议过一遍 P0：0 地址/0 句柄/空批）');
    return;
  }
  console.log(`[rule_weights] 命中 ${hits.length} 条，按"权重+命中"排序（Top ${topN}，着色器域已提权）：`);
  for (const h of hits.slice(0, topN)) {
    console.log(`  #${h.rule.id} (权重 ${effectiveWeight(h.rule).weight}, 违规 ${h.rule.violations}, score ${h.score}) ${h.rule.title}`);
    console.log(`      命中: ${h.matched.join('、')}`);
  }
}

function cmdViolate(db, id) {
  const rule = db.rules.find((r) => r.id === id);
  if (!rule) {
    console.error(`[rule_weights] 找不到规则 #${id}`);
    process.exitCode = 1;
    return;
  }
  const before = rule.weight;
  rule.violations = (rule.violations || 0) + 1;
  rule.lastViolated = today();
  rule.weight = recompute(db, rule);
  save(db);
  console.log(`[rule_weights] 规则 #${rule.id} 记一次违规：violations=${rule.violations}，权重 ${before} → ${rule.weight}`);
  console.log(`     ${rule.title}`);
}

const [cmd, ...rest] = process.argv.slice(2);
const db = load();
switch (cmd) {
  case 'list':
    cmdList(db);
    break;
  case 'match':
    cmdMatch(db, rest[0] || '', Number(rest[1] || 5));
    break;
  case 'violate':
    cmdViolate(db, Number(rest[0]));
    break;
  default:
    console.log('用法: node Tools/rule_weights.mjs <list|match|violate> [参数...]');
    process.exitCode = 1;
}
