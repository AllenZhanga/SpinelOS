'use strict';
const fields = ['plain', 'rich', 'controlled', 'password', 'bounded'].map(id => document.getElementById(id));
const compositions = new Map(fields.map(field => [field, '']));
const events = [];
let active = fields[0], controlledValue = '', pasteDelay = 0;
const value = field => field.isContentEditable ? field.textContent : field.value;
function setValue(field, text) {
  if (field.isContentEditable) field.textContent = text;
  else field.value = text;
}
for (const field of fields) {
  field.addEventListener('paste', event => {
    if (!pasteDelay) return;
    event.preventDefault();
    const text = event.clipboardData.getData('text/plain'), delay = pasteDelay;
    pasteDelay = 0;
    setTimeout(() => document.execCommand('insertText', false, text), delay);
  });
  for (const type of ['compositionstart', 'compositionupdate', 'compositionend', 'beforeinput', 'input', 'keydown', 'keyup', 'focus', 'blur']) {
    field.addEventListener(type, event => {
      if (type === 'compositionstart' || type === 'compositionupdate') compositions.set(field, event.data || '');
      if (type === 'compositionend') compositions.set(field, '');
      if (events.length < 4096) events.push({ field: field.id, type, data: event.data || '',
        composing: !!event.isComposing, inputType: event.inputType || '', key: event.key || '', value: value(field) });
    });
  }
}
fields[2].addEventListener('input', event => {
  if (event.isComposing) return;
  controlledValue = fields[2].value;
  queueMicrotask(() => { fields[2].value = controlledValue; });
});
window.probe = command => {
  if (command === 'full') {
    setValue(active, 'x'); active.setSelectionRange(1, 1); return 'OK';
  }
  if (command === 'paste-delay') { pasteDelay = 180; return 'OK'; }
  if (command === 'seed') {
    setValue(active, 'A🙂B');
    if (active === fields[2]) controlledValue = 'A🙂B';
    return 'OK';
  }
  const selection = /^select:(\d+):(\d+)$/.exec(command);
  if (selection) {
    const start = Number(selection[1]), end = Number(selection[2]);
    if (end > value(active).length || start > end) return 'ERROR';
    if (active.isContentEditable) {
      const range = document.createRange();
      range.setStart(active.firstChild, start); range.setEnd(active.firstChild, end);
      window.getSelection().removeAllRanges(); window.getSelection().addRange(range);
    } else active.setSelectionRange(start, end);
    return 'OK';
  }
  if (command.startsWith('field:')) {
    const field = fields.find(field => field.id === command.slice(6));
    if (!field) return 'ERROR';
    active = field; field.focus(); return 'OK';
  }
  if (command === 'ready') return document.hasFocus() && document.activeElement === active ? '1' : '0';
  if (command === 'text') return value(active);
  if (command === 'preedit') return compositions.get(active);
  if (command === 'events') return JSON.stringify(events.slice(-16).map(event => ({ ...event,
    data: event.data.slice(0, 40), value: event.value.slice(-80) })));
  if (command.startsWith('value:')) {
    const field = fields.find(field => field.id === command.slice(6));
    return field ? value(field) : 'ERROR';
  }
  if (command === 'leaked') return String(events.filter(event => event.field === active.id &&
    event.type === 'input' && !event.composing && /[a-z]/i.test(event.data)).length);
  if (command === 'cycles') return String(events.filter(event => event.field === active.id && event.type === 'compositionend').length);
  if (command === 'clear') {
    setValue(active, ''); compositions.set(active, ''); events.length = 0;
    if (active === fields[2]) controlledValue = '';
    return 'OK';
  }
  return 'ERROR';
};
active.focus();
