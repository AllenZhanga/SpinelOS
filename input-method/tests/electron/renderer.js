'use strict';
const fields = ['plain', 'rich', 'controlled', 'password'].map(id => document.getElementById(id));
const compositions = new Map(fields.map(field => [field, '']));
const events = [];
let active = fields[0], controlledValue = '';
const value = field => field.isContentEditable ? field.textContent : field.value;
function setValue(field, text) {
  if (field.isContentEditable) field.textContent = text;
  else field.value = text;
}
for (const field of fields) {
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
