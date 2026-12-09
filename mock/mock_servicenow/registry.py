"""Table and field metadata: the single source the mock derives everything from.

Storage, wire rendering and the metadata tables (sys_db_object, sys_dictionary,
sys_choice) are all generated from these definitions, so the metadata an
extension reads always describes the data it then gets.

Hierarchies are stored table-per-hierarchy, as ServiceNow does: all classes
under a root (task, cmdb_ci, ...) share one physical table and are told apart
by sys_class_name.
"""

from __future__ import annotations

from dataclasses import dataclass, field

# internal_type -> DuckDB storage type
STORAGE = {
    "GUID": "VARCHAR",
    "string": "VARCHAR",
    "translated_text": "VARCHAR",
    "html": "VARCHAR",
    "email": "VARCHAR",
    "url": "VARCHAR",
    "sys_class_name": "VARCHAR",
    "journal_input": "VARCHAR",
    "reference": "VARCHAR",
    "glide_list": "VARCHAR",
    "password2": "VARCHAR",
    "translated_html": "VARCHAR",
    "translated_field": "VARCHAR",
    "workflow": "VARCHAR",
    "integer": "INTEGER",
    "longint": "BIGINT",
    "boolean": "BOOLEAN",
    "decimal": "DOUBLE",
    "float": "DOUBLE",
    "currency": "DECIMAL(18,4)",  # an instance reads back converted amounts with 4 decimals (A-26)
    "glide_date_time": "TIMESTAMP",
    "due_date": "TIMESTAMP",
    "glide_date": "DATE",
    "glide_duration": "BIGINT",  # seconds
}

NUMERIC = {"integer", "longint", "decimal", "float", "currency", "glide_duration"}
TEMPORAL = {"glide_date_time", "due_date", "glide_date"}
STRINGY = {"GUID", "string", "translated_text", "html", "email", "url", "sys_class_name",
           "journal_input", "reference", "glide_list", "password2", "translated_html",
           "translated_field", "workflow"}


@dataclass(frozen=True)
class Field:
    name: str
    internal_type: str
    label: str = ""
    reference: str | None = None
    choices: tuple[tuple[str, str], ...] = ()
    suggestions: tuple[str, ...] = ()  # sys_choice rows of a free-text field (dictionary choice = 2)
    retired: tuple[tuple[str, str, str], ...] = ()  # inactive sys_choice rows: value, label, dependent_value
    max_length: int = 40
    read_only: bool = False
    mandatory: bool = False
    display: bool = False

    def choice_label(self, raw: str) -> str:
        for value, label in self.choices:
            if value == raw:
                return label
        return raw


@dataclass
class Table:
    name: str
    label: str
    super_class: str | None = None
    fields: list[Field] = field(default_factory=list)  # own fields only
    number_prefix: str | None = None
    extendable: bool = False
    # sys_choice rows of its own for inherited fields: on an instance, incident has its own list for task's state
    choice_lists: dict[str, tuple[tuple[str, str], ...]] = field(default_factory=dict)


TABLES: dict[str, Table] = {}


def define(table: Table) -> Table:
    TABLES[table.name] = table
    return table


def get(name: str) -> Table | None:
    return TABLES.get(name)


def ancestors(name: str) -> list[str]:
    """[root, ..., name]"""
    chain = []
    t = TABLES.get(name)
    while t is not None:
        chain.append(t.name)
        t = TABLES.get(t.super_class) if t.super_class else None
    return list(reversed(chain))


def root(name: str) -> str:
    return ancestors(name)[0]


def descendants(name: str) -> list[str]:
    """name and every class extending it."""
    out = [name]
    for t in TABLES.values():
        if t.super_class == name:
            out.extend(descendants(t.name))
    return out


def fields(name: str) -> list[Field]:
    """All fields visible on a table: inherited first, then own."""
    seen: dict[str, Field] = {}
    for cls in ancestors(name):
        for f in TABLES[cls].fields:
            seen[f.name] = f
    return list(seen.values())


def field_map(name: str) -> dict[str, Field]:
    return {f.name: f for f in fields(name)}


def hierarchy_fields(root_name: str) -> dict[str, Field]:
    """Union of the fields of every class under a root: the physical columns."""
    out: dict[str, Field] = {}
    for cls in descendants(root_name):
        for f in fields(cls):
            out.setdefault(f.name, f)
    return out


def display_field(name: str) -> str:
    for f in fields(name):
        if f.display:
            return f.name
    return "sys_id"


def physical_table(name: str) -> str:
    return "t_" + root(name)


# ------------------------------------------------------------ definitions ----

def _sys(extendable: bool) -> list[Field]:
    fs = [
        Field("sys_id", "GUID", "Sys ID", max_length=32, read_only=True),
        Field("sys_created_on", "glide_date_time", "Created", read_only=True),
        Field("sys_created_by", "string", "Created by", read_only=True),
        Field("sys_updated_on", "glide_date_time", "Updated", read_only=True),
        Field("sys_updated_by", "string", "Updated by", read_only=True),
        Field("sys_mod_count", "integer", "Updates", read_only=True),
    ]
    if extendable:
        fs.append(Field("sys_class_name", "sys_class_name", "Class", max_length=80))
    return fs


STATE_TASK = (("1", "New"), ("2", "In Progress"), ("3", "On Hold"), ("6", "Resolved"), ("7", "Closed"), ("8", "Canceled"))
PRIORITY = (("1", "1 - Critical"), ("2", "2 - High"), ("3", "3 - Moderate"), ("4", "4 - Low"), ("5", "5 - Planning"))
IMPACT = (("1", "1 - High"), ("2", "2 - Medium"), ("3", "3 - Low"))
INSTALL_STATUS = (("1", "Installed"), ("2", "On Order"), ("6", "In Stock"), ("7", "Retired"), ("100", "Absent"))
CATEGORY = (("inquiry", "Inquiry / Help"), ("software", "Software"), ("hardware", "Hardware"),
            ("network", "Network"), ("database", "Database"))
CHANGE_TYPE = (("normal", "Normal"), ("standard", "Standard"), ("emergency", "Emergency"))
RISK = (("2", "High"), ("3", "Moderate"), ("4", "Low"))
DISCOVERY_SOURCE = (("ServiceNow", "ServiceNow"), ("ImportSet", "ImportSet"), ("ManualStagingTable", "ManualStagingTable"),
                    ("DuckDB", "DuckDB"))

#: staging table -> its transform maps (as configured on an instance): target, coalesce fields, field maps, fields mapped by display
TRANSFORM_MAPS: dict[str, list[dict]] = {
    "u_imp_duckdb_incident": [{
        "name": "DuckDB incident", "target": "incident", "coalesce": ["correlation_id"],
        "fields": {"u_correlation_id": "correlation_id", "u_short_description": "short_description", "u_caller": "caller_id",
                   "u_urgency": "urgency"},
        "display": {"caller_id"},
    }],
}


def _install() -> None:
    # metadata tables (not extendable)
    define(Table("sys_db_object", "Table", fields=_sys(False) + [
        Field("name", "string", "Name", max_length=80, display=True),
        Field("label", "string", "Label", max_length=80),
        Field("super_class", "reference", "Extends table", reference="sys_db_object", max_length=32),
        Field("is_extendable", "boolean", "Extensible"),
    ]))
    define(Table("sys_dictionary", "Dictionary Entry", fields=_sys(False) + [
        Field("name", "string", "Table", max_length=80),
        Field("element", "string", "Column name", max_length=80),
        Field("column_label", "string", "Column label", max_length=80, display=True),
        Field("internal_type", "string", "Type", max_length=40),
        Field("reference", "string", "Reference", max_length=80),
        Field("max_length", "integer", "Max length"),
        Field("read_only", "boolean", "Read only"),
        Field("mandatory", "boolean", "Mandatory"),
        Field("display", "boolean", "Display"),
        Field("active", "boolean", "Active"),
        Field("choice", "integer", "Choice"),  # 0 none, 1 and 3 dropdown, 2 suggestions
    ]))
    define(Table("sys_dictionary_override", "Dictionary Entry Override", fields=_sys(False) + [
        Field("name", "string", "Table", max_length=80),
        Field("element", "string", "Column name", max_length=80),
        Field("display_override", "boolean", "Override display value"),
    ]))
    define(Table("sys_choice", "Choice", fields=_sys(False) + [
        Field("name", "string", "Table", max_length=80),
        Field("element", "string", "Element", max_length=80),
        Field("value", "string", "Value", max_length=80),
        Field("label", "string", "Label", max_length=80, display=True),
        Field("sequence", "integer", "Sequence"),
        Field("inactive", "boolean", "Inactive"),
        Field("language", "string", "Language", max_length=10),
        Field("dependent_value", "string", "Dependent value", max_length=100),
    ]))
    define(Table("sys_journal_field", "Journal Entry", fields=_sys(False) + [
        Field("name", "string", "Table", max_length=80),
        Field("element", "string", "Element", max_length=80),
        Field("element_id", "GUID", "Element ID", max_length=32),
        Field("value", "string", "Value", max_length=4000, display=True),
    ]))
    # one row per changed field of an update, as text: '1'/'0' for booleans, UTC times, sys_ids for references; a journal
    # entry has oldvalue 'JOURNAL FIELD ADDITION'; a delete is fieldname 'DELETED' with record_checkpoint -1. Inserts are
    # not audited. Like on an instance, its read ACL is the table's own, not that of the audited records.
    define(Table("sys_audit", "Audit", fields=_sys(False) + [
        Field("tablename", "string", "Table name", max_length=80),
        Field("fieldname", "string", "Field name", max_length=80),
        Field("documentkey", "string", "Document key", max_length=32),
        Field("oldvalue", "string", "Old value", max_length=8000),
        Field("newvalue", "string", "New value", max_length=8000),
        Field("user", "string", "User", max_length=255),
        Field("record_checkpoint", "integer", "Record checkpoint"),
        Field("internal_checkpoint", "string", "Internal checkpoint", max_length=40),
        Field("reason", "string", "Reason", max_length=255),
    ]))
    # attachment records; their bytes are kept by the store. Read through the Attachment API with the parent's rights.
    define(Table("sys_attachment", "Attachment", fields=_sys(False) + [
        Field("file_name", "string", "File name", max_length=100, display=True),
        Field("content_type", "string", "Content type", max_length=100),
        Field("size_bytes", "integer", "Size bytes"),
        Field("table_name", "string", "Table name", max_length=80),
        Field("table_sys_id", "string", "Table sys ID", max_length=32),
    ]))
    define(Table("sys_audit_delete", "Deleted Record", fields=_sys(False) + [
        Field("tablename", "string", "Table", max_length=80, display=True),
        Field("documentkey", "GUID", "Document key", max_length=32),
    ]))

    # people
    define(Table("sys_user", "User", fields=_sys(False) + [
        Field("name", "string", "Name", max_length=151, display=True),
        Field("user_name", "string", "User ID", max_length=100),
        Field("email", "email", "Email", max_length=100),
        Field("active", "boolean", "Active"),
        Field("department", "string", "Department", max_length=80),
    ]))
    define(Table("sys_user_group", "Group", fields=_sys(False) + [
        Field("name", "string", "Name", max_length=80, display=True),
        Field("description", "string", "Description", max_length=1000),
        Field("manager", "reference", "Manager", reference="sys_user", max_length=32),
        Field("active", "boolean", "Active"),
    ]))

    # import sets: rows a transform map turns into records of other tables
    define(Table("sys_import_set_row", "Import Set Row", extendable=True, fields=_sys(True) + [
        Field("sys_import_set", "string", "Set", read_only=True),
        Field("sys_import_state", "string", "State", read_only=True),
        Field("sys_target_table", "string", "Target table", read_only=True),
        Field("sys_target_sys_id", "string", "Target record", read_only=True),
        Field("sys_row_error", "string", "Row error", read_only=True, max_length=4000),
    ]))
    define(Table("u_imp_duckdb_incident", "DuckDB incident import", super_class="sys_import_set_row", fields=[
        Field("u_correlation_id", "string", "Correlation ID", max_length=100),
        Field("u_short_description", "string", "Short description", max_length=160),
        Field("u_caller", "string", "Caller", max_length=100),
        Field("u_urgency", "string", "Urgency", max_length=40),
    ]))

    # CMDB
    define(Table("cmdb_ci", "Configuration Item", extendable=True, fields=_sys(True) + [
        Field("name", "string", "Name", max_length=255, display=True),
        Field("discovery_source", "string", "Discovery source", choices=DISCOVERY_SOURCE, max_length=40),
        Field("serial_number", "string", "Serial number", max_length=255),
        Field("asset_tag", "string", "Asset tag", max_length=40),
        Field("install_status", "integer", "Status", choices=INSTALL_STATUS),
        Field("cost_center", "string", "Cost center", max_length=40),
        Field("u_sap_asset", "string", "SAP asset", max_length=40),
    ]))
    define(Table("cmdb_ci_computer", "Computer", super_class="cmdb_ci", extendable=True, fields=[
        Field("ram", "integer", "RAM (MB)"),
        Field("os", "string", "Operating System", max_length=100),
    ]))
    define(Table("cmdb_ci_server", "Server", super_class="cmdb_ci_computer", fields=[
        Field("classification", "string", "Classification", max_length=40),
    ]))

    # tasks
    define(Table("task", "Task", extendable=True, number_prefix="TASK", fields=_sys(True) + [
        Field("number", "string", "Number", display=True, read_only=True),
        Field("short_description", "string", "Short description", max_length=160,
              suggestions=("Reset my password", "Issue with email")),
        Field("description", "string", "Description", max_length=4000),
        Field("state", "integer", "State", choices=STATE_TASK),
        Field("impact", "integer", "Impact", choices=IMPACT),
        Field("urgency", "integer", "Urgency", choices=IMPACT),
        Field("priority", "integer", "Priority", choices=PRIORITY),
        Field("active", "boolean", "Active"),
        Field("assignment_group", "reference", "Assignment group", reference="sys_user_group", max_length=32),
        Field("assigned_to", "reference", "Assigned to", reference="sys_user", max_length=32),
        Field("opened_by", "reference", "Opened by", reference="sys_user", max_length=32),
        Field("cmdb_ci", "reference", "Configuration item", reference="cmdb_ci", max_length=32),
        Field("opened_at", "glide_date_time", "Opened"),
        Field("closed_at", "glide_date_time", "Closed"),
        Field("due_date", "due_date", "Due date"),
        Field("work_start", "glide_date_time", "Actual start"),
        Field("knowledge", "boolean", "Knowledge"),
        Field("correlation_id", "string", "Correlation ID", max_length=100),
        Field("business_duration", "glide_duration", "Business duration"),
        Field("watch_list", "glide_list", "Watch list", reference="sys_user", max_length=4000),
        Field("work_notes", "journal_input", "Work notes", max_length=4000),
        Field("comments", "journal_input", "Additional comments", max_length=4000),
    ]))
    define(Table("incident", "Incident", super_class="task", number_prefix="INC", choice_lists={"state": STATE_TASK}, fields=[
        Field("caller_id", "reference", "Caller", reference="sys_user", max_length=32),
        Field("problem_id", "reference", "Problem", reference="problem", max_length=32),
        Field("parent_incident", "reference", "Parent Incident", reference="incident", max_length=32),
        Field("category", "string", "Category", choices=CATEGORY, retired=(("dns", "DNS", "network"),)),
        Field("close_code", "string", "Resolution code", max_length=40),
        Field("resolved_at", "glide_date_time", "Resolved"),
        Field("business_stc", "integer", "Business resolve time"),
        Field("u_sap_equipment", "string", "SAP equipment", max_length=18),
    ]))
    define(Table("problem", "Problem", super_class="task", number_prefix="PRB", fields=[
        Field("known_error", "boolean", "Known error"),
    ]))
    define(Table("change_request", "Change Request", super_class="task", number_prefix="CHG", fields=[
        Field("type", "string", "Type", choices=CHANGE_TYPE),
        Field("risk", "integer", "Risk", choices=RISK),
        Field("start_date", "glide_date_time", "Planned start date"),
        Field("end_date", "glide_date_time", "Planned end date"),
    ]))
    define(Table("sc_req_item", "Requested Item", super_class="task", number_prefix="RITM", fields=[
        Field("quantity", "integer", "Quantity"),
        Field("price", "currency", "Price"),
        Field("u_computer", "reference", "Computer", reference="cmdb_ci_computer", max_length=32),
        Field("u_sap_po", "string", "SAP purchase order", max_length=10),
    ]))

    # knowledge (field names and types as on an instance)
    define(Table("kb_knowledge_base", "Knowledge Base", fields=_sys(False) + [
        Field("title", "translated_text", "Title", max_length=100, display=True),
        Field("active", "boolean", "Active"),
        Field("owner", "reference", "Owner", reference="sys_user", max_length=32),
    ]))
    define(Table("kb_category", "Category", fields=_sys(False) + [
        Field("label", "translated_text", "Label", max_length=100, display=True),
    ]))
    define(Table("kb_knowledge", "Knowledge", number_prefix="KB", fields=_sys(False) + [
        Field("number", "string", "Number", max_length=40, display=True),
        Field("short_description", "string", "Short description", max_length=160),
        Field("text", "translated_html", "Article body", max_length=65000),
        Field("workflow_state", "workflow", "Workflow", max_length=40,
              choices=(("draft", "Draft"), ("review", "Review"), ("published", "Published"), ("retired", "Retired"))),
        Field("kb_knowledge_base", "reference", "Knowledge base", reference="kb_knowledge_base", max_length=32),
        Field("kb_category", "reference", "Category", reference="kb_category", max_length=32),
        Field("author", "reference", "Author", reference="sys_user", max_length=32),
        Field("valid_to", "glide_date", "Valid to"),
        Field("sys_view_count", "integer", "View count"),
        Field("active", "boolean", "Active"),
    ]))
    define(Table("kb_use", "Knowledge Use", fields=_sys(False) + [
        Field("article", "reference", "Article", reference="kb_knowledge", max_length=32),
        Field("user", "reference", "User", reference="sys_user", max_length=32),
        Field("viewed", "boolean", "Viewed"),
        Field("used", "boolean", "Used"),
        Field("times_viewed", "integer", "Times viewed"),
    ]))
    define(Table("kb_feedback", "Knowledge Feedback", fields=_sys(False) + [
        Field("article", "reference", "Article", reference="kb_knowledge", max_length=32),
        Field("user", "reference", "User", reference="sys_user", max_length=32),
        Field("rating", "integer", "Rating"),
        Field("useful", "string", "Helpful", max_length=40),
        Field("comments", "string", "Comments", max_length=4000),
        Field("flagged", "boolean", "Flagged"),
    ]))

    # the variables of requested items: question (item_option_new), answer (sc_item_option), link (sc_item_option_mtom)
    define(Table("sc_cat_item", "Catalog Item", fields=_sys(False) + [
        Field("name", "translated_field", "Name", max_length=100, display=True),
    ]))
    define(Table("item_option_new", "Variable", fields=_sys(False) + [
        Field("name", "string", "Name", max_length=100),
        Field("question_text", "translated_field", "Question", max_length=255, display=True),
        Field("type", "string", "Type", max_length=40),
        Field("cat_item", "reference", "Catalog item", reference="sc_cat_item", max_length=32),
        Field("order", "integer", "Order"),
        Field("active", "boolean", "Active"),
    ]))
    define(Table("sc_item_option", "Options", fields=_sys(False) + [
        Field("item_option_new", "reference", "Question", reference="item_option_new", max_length=32),
        Field("value", "string", "Value", max_length=4000, display=True),
        Field("order", "integer", "Order"),
    ]))
    define(Table("sc_item_option_mtom", "Variable Ownership", fields=_sys(False) + [
        Field("request_item", "reference", "Parent item", reference="sc_req_item", max_length=32),
        Field("sc_item_option", "reference", "Dependent item", reference="sc_item_option", max_length=32, display=True),
    ]))


_install()


def define_synthetic(name: str) -> Table:
    """A flat custom table for scale tests (u_synth_*)."""
    t = Table(name, name, fields=_sys(False) + [
        Field("u_name", "string", "Name", max_length=80, display=True),
        Field("u_value", "integer", "Value"),
        Field("u_amount", "decimal", "Amount"),
        Field("u_flag", "boolean", "Flag"),
        Field("u_ts", "glide_date_time", "Timestamp"),
    ])
    return define(t)
